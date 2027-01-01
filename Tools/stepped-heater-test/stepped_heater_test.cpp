// Host test of stepped heater power (M950 H C W), see README.md. Every scenario runs the real LocalHeater::Spin once per 250ms
// against a simulated bed and checks the requirements that hold at all times: the power is 0, 1/3, 2/3 or 1, it rises by one step
// at a time and at most every 2s, and there is no heater fault.

#include <deque>
#include <string>
#include <vector>

#include <Heating/LocalHeater.h>
#include <General/SafeVsnprintf.h>
#include <GCodes/GCodeBuffer/GCodeBuffer.h>
#include <Platform/RepRap.h>
#include <Platform/Event.h>

static uint32_t now = 1000;
uint32_t millis() noexcept { return now; }
float fastSqrtf(float f) noexcept { return sqrtf(f); }						// an FPU instruction in the firmware

RepRap reprap;
float PwmPort::portValue = 0.0;
PwmFrequency PwmPort::portFrequency = 0;
uint32_t PwmPort::portMilliHz = 0;
bool PwmPort::slowPin = false;
static FILE *trace = nullptr;

static LocalHeater *heater = nullptr;
static float sensorTemperature = 20.0;
static bool sensorFails = false;
static std::string faultText;
static std::string messages;
static int failures = 0;

#define CHECK(_cond, ...) do { if (!(_cond)) { ++failures; printf("  FAIL %s:%d %s: ", __FILE__, __LINE__, #_cond); printf(__VA_ARGS__); printf("\n"); } } while (false)

float Heat::GetSensorTemperature(int, TemperatureError& err) const noexcept
{
	err = (sensorFails) ? TemperatureError::openCircuit : TemperatureError::ok;
	return (sensorFails) ? BadErrorTemperature : sensorTemperature;
}
void Heat::SwitchOffAll(bool) noexcept { heater->SwitchOff(); }
void Platform::Message(MessageType, const char *text) noexcept { messages += text; }
void Platform::MessageF(MessageType, const char *fmt, ...) noexcept
{
	char buf[300]; va_list v; va_start(v, fmt); SafeVsnprintf(buf, sizeof(buf), fmt, v); va_end(v); messages += buf;
}
void Event::AddEventV(EventType, uint16_t, CanAddress, uint8_t, const char *format, va_list vargs) noexcept
{
	char buf[300]; SafeVsnprintf(buf, sizeof(buf), format, vargs); faultText = buf;
}

// The W parameter of M950
static MainsLoad W(std::vector<float> values)
{
	GCodeBuffer gb; gb.array = values;
	MainsLoad load; load.Read(gb);
	return load;
}

// The bed of the CHX350 as measured on 2027-01-01: the heater mat with the sensor, and the plate that it heats. The M307 values are
// those of its configuration, which fit the long term but not the mat. With plate = false it is the first order system that the model describes.
struct Bed
{
	bool plateBed;
	float heatingRate, coolingRate, ambient = 20.0, temperature = 20.0, plate = 20.0;
	std::deque<float> delayed;

	explicit Bed(bool p = true) : plateBed(p), heatingRate((p) ? 0.766 : 0.25), coolingRate((p) ? 0.112 : 0.1), delayed((p) ? 10 : 12, 20.0) { }

	float Loss(float t) const { const float rise = (t - ambient) * 0.01; return coolingRate * copysignf(powf(fabsf(rise), 1.35), rise); }
	void Start(float t) { temperature = plate = sensorTemperature = t; for (float& d : delayed) { d = t; } }
	void Step(float pwm)
	{
		if (plateBed)
		{
			const float flow = 0.0271 * (temperature - plate);
			temperature += 0.25 * (pwm * heatingRate - flow);
			plate += 0.25 * (0.229 * flow - Loss(plate));
		}
		else
		{
			temperature += 0.25 * (pwm * heatingRate - Loss(temperature));
		}
		delayed.push_back(temperature);
		sensorTemperature = lrintf(delayed.front() * 50.0) * 0.02;		// resolution of the reading
		delayed.pop_front();
	}
};

static int ToLevel(float out) { return (int)lrintf(out * 3); }

// Checks of the output that hold for every heater at all times
struct OutputCheck
{
	int level = 0;
	uint32_t lastChange = 0;
	size_t numChanges = 0;

	void Check(float out, bool tuning, bool switchedOff)
	{
		const int newLevel = ToLevel(out);
		CHECK(out == (float)newLevel/3 && newLevel >= 0 && newLevel <= 3, "output %.3f", (double)out);
		CHECK(PwmPort::portMilliHz == ((newLevel == 1 || newLevel == 2) ? 33333u : 0u), "level %d at %umHz", newLevel, PwmPort::portMilliHz);
		if (newLevel != level)
		{
			if (newLevel > level && !tuning)
			{
				CHECK(newLevel == level + 1, "from %d to %d", level, newLevel);
				// When the test itself switches the heater off, that is up to one tick before we see it here
				CHECK(now - lastChange >= ((switchedOff) ? 1750 : 2000), "up after %ums", now - lastChange);
			}
			level = newLevel; lastChange = now; ++numChanges;
		}
	}
};

struct Rig
{
	Bed bed;
	OutputCheck check;
	bool expectFault = false;
	bool switchedOff = false;									// true while the test itself switches the heater off
	bool tuning = false;
	float minT, maxT, sumT, sumSquares, sumPwm; uint32_t numT; size_t firstChange;

	explicit Rig(float power = 1760.0, bool plateBed = true, float start = 20.0) : bed(plateBed)
	{
		now += 10000000;
		faultText.clear(); messages.clear(); sensorFails = false; bed.Start(start);
		PwmPort::portValue = 0.0; PwmPort::portMilliHz = 0;
		String<StringLength256> reply;
		heater = new LocalHeater(0, W({ power }));
		heater->ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef());
		heater->SetAsBedHeater();
		M307(1.0);
		GCodeBuffer m143; m143.params = {{'S', 120}}; heater->ConfigureMonitor(m143, reply.GetRef());
		GCodeBuffer m570; m570.params = {{'P', 5}, {'T', 10}}; heater->ConfigureFaultDetectionParameters(m570, reply.GetRef());
		ResetStats();
		Tick();												// SwitchOn needs a first temperature reading
	}
	~Rig() { delete heater; heater = nullptr; CHECK(PwmPort::portValue == 0.0, "deleted heater still on"); }

	GCodeResult M307(float maxPwm, float inverted = 0, float r = 0.25, float k = 0.1, float d = 3.0)
	{
		String<StringLength256> reply;
		GCodeBuffer gb; gb.params = {{'R', r}, {'K', k}, {'D', d}, {'E', 1.35}, {'S', maxPwm}, {'B', 0}, {'I', inverted}};
		return heater->SetOrReportModel(0, gb, reply.GetRef());
	}
	void Set(float t)
	{
		String<StringLength256> reply;
		heater->SetTemperature(t, true);
		CHECK(Succeeded(heater->SetActiveOrStandby(true, reply.GetRef())), "%s", reply.c_str());
	}
	void ResetStats() { minT = 1000.0; maxT = -1000.0; sumT = sumSquares = sumPwm = 0.0; numT = 0; firstChange = check.numChanges; }
	float Mean() const { return sumT/numT; }

	void Tick()
	{
		now += 250;
		heater->Spin();
		const float out = PwmPort::portValue;
		check.Check(out, tuning, switchedOff);
		if (trace != nullptr) { fprintf(trace, "%d\n", ToLevel(out)); }
		CHECK(expectFault || faultText.empty(), "fault: %s", faultText.c_str());
		if (!expectFault) { faultText.clear(); }
		bed.Step(out);
		minT = std::min(minT, sensorTemperature); maxT = std::max(maxT, sensorTemperature);
		sumT += sensorTemperature; sumPwm += out; ++numT;
	}
	void Run(float seconds) { for (int i = 0; i < seconds * 4; ++i) { Tick(); } }
	void RunUntil(float t) { ResetStats(); while (sensorTemperature < t && numT < 20000) { Tick(); } CHECK(numT < 20000, "never reached %.1f", (double)t); }

	// Statistics since ResetStats while holding: at most two changes of the power per 10s
	void CheckHolding(const char *name, float target, float maxMeanError, float maxDeviation)
	{
		const size_t changes = check.numChanges - firstChange;
		printf("  %-38s mean %+.2f  deviation %+.2f..%+.2f  power %.3f  changes/min %.1f\n",
				name, (double)(Mean() - target), (double)(minT - target), (double)(maxT - target), (double)(sumPwm/numT), changes * 240.0/numT);
		CHECK(fabsf(Mean() - target) <= maxMeanError, "mean %.2f", (double)Mean());
		CHECK(minT >= target - maxDeviation && maxT <= target + maxDeviation, "deviation");
		CHECK(changes <= numT/20 + 2, "%zu changes", changes);
	}
};

// Heat up, then look at the first 10 minutes after reaching the target, as in the test on the printer, and at the hour after that
static void HeatUpAndHold(Rig& r, float target, const char *what, float maxFirst = 3.0, float maxDeviation = 1.8)
{
	char name[80]; SafeSnprintf(name, sizeof(name), "%.0fC %s, first 10 min", (double)target, what);
	r.Set(target); r.RunUntil(target - 1.5);
	r.ResetStats(); r.Run(600); r.CheckHolding(name, target, 1.0, maxFirst);
	r.ResetStats(); r.Run(3600); r.CheckHolding("  the next hour", target, 0.3, maxDeviation);
	CHECK(fabsf(heater->GetAveragePWM() - r.sumPwm/r.numT) <= 0.1, "avgPwm %.3f", (double)heater->GetAveragePWM());
}

#define TEST(_name) static void _name()

TEST(TestHold)
{
	// Full power without a gap until close to the setpoint
	{
		Rig r; r.Set(110.0); r.Run(5);
		while (PwmPort::portValue == 1.0) { r.Tick(); }
		CHECK(sensorTemperature > 105.0, "gap at %.1f", (double)sensorTemperature);
	}
	{ Rig r(1760.0, true, 50.0); for (float t : { 60.0f, 80.0f, 90.0f, 110.0f }) { HeatUpAndHold(r, t, "after the last"); } }	// the plate follows more slowly
	{ Rig r; HeatUpAndHold(r, 110.0, "from cold"); }
	{ Rig r; HeatUpAndHold(r, 60.0, "from cold"); }
	// Little power: a low temperature in a warm room, and a hot chamber
	{ Rig r(1760.0, true, 30.0); r.bed.ambient = 30.0; HeatUpAndHold(r, 45.0, "in 30C"); }
	{ Rig r(1760.0, true, 95.0); r.bed.ambient = 95.0; HeatUpAndHold(r, 110.0, "in 95C"); }
}

TEST(TestWrongModel)
{
	const float beds[][2] = { { 1.3, 1.0 }, { 0.8, 1.0 }, { 1.0, 1.4 }, { 1.3, 1.4 } };
	for (const auto& b : beds)
	{
		Rig r; r.bed.heatingRate *= b[0]; r.bed.coolingRate *= b[1];
		char name[40]; SafeSnprintf(name, sizeof(name), "power %.0f%% loss %.0f%%", (double)(b[0] * 100), (double)(b[1] * 100));
		HeatUpAndHold(r, 85.0, name, 4.0, 2.5);
	}
	{ Rig r; r.M307(1.0, 0, 0.142, 0.091, 2.5); HeatUpAndHold(r, 110.0, "R0.142 K0.091 D2.5"); }
	{ Rig r(1760.0, false); HeatUpAndHold(r, 60.0, "bed like the model"); HeatUpAndHold(r, 110.0, "bed like the model"); }
	{ Rig r(1760.0, false); r.bed.coolingRate *= 1.4; HeatUpAndHold(r, 110.0, "like the model, loss 140%"); }
}

TEST(TestOtherPowers)
{
	for (float power : { 300.0f, 880.0f }) { Rig r(power); r.bed.heatingRate *= 0.8; char name[20]; SafeSnprintf(name, sizeof(name), "%.0fW", (double)power); HeatUpAndHold(r, 85.0, name); }
}

TEST(TestDisturbance)
{
	{
		Rig r; r.Set(110.0); r.Run(3600);
		r.bed.coolingRate *= 1.4;									// the fans go to full power
		r.ResetStats(); r.Run(900); r.CheckHolding("110C, loss +40% while holding", 110.0, 1.0, 3.0);
		r.ResetStats(); r.Run(3600); r.CheckHolding("  after 15 minutes", 110.0, 0.3, 2.0);
		r.bed.temperature -= 9.0;									// a cold load on the bed
		r.Run(300); r.ResetStats(); r.Run(600); r.CheckHolding("  5 minutes after a drop by 9C", 110.0, 0.5, 2.5);
	}

	// One wrong reading at full power must not spoil the control for good
	Rig s; s.Set(85.0); s.Run(20); s.bed.delayed.front() += 4.0; s.Tick(); HeatUpAndHold(s, 85.0, "after a wrong reading", 5.0, 2.0);
}

TEST(TestSetpointChanges)
{
	Rig r; r.Set(60.0); r.Run(1200);
	const float targets[] = { 70, 60, 75, 62, 80, 60, 65, 63, 85, 60 };
	for (float t : targets) { r.Set(t); r.Run(60); }
	r.Run(1200); r.ResetStats(); r.Run(1800); r.CheckHolding("60C after ten setpoint changes", 60.0, 0.3, 2.0);

	// The same setpoint again and again must not disturb the periods or raise a fault
	r.ResetStats();
	for (int i = 0; i < 300; ++i) { r.Set(60.0); r.Run(4); }
	r.CheckHolding("60C set every 4s", 60.0, 0.3, 2.0);

	// Small steps
	r.Set(62.0); r.Run(120); r.ResetStats(); r.Run(600); r.CheckHolding("62C, 2 minutes after a step of 2C", 62.0, 0.5, 2.0);

	// Off and on again
	r.switchedOff = true;
	for (int i = 0; i < 60; ++i) { heater->SwitchOff(); r.Tick(); r.Set(80.0); r.Run(i % 9); }
}

TEST(TestCoolDown)
{
	// To a lower setpoint: off, then hold without going far below it
	Rig r; r.Set(110.0); r.Run(3600); r.Set(70.0);
	r.ResetStats(); while (sensorTemperature > 71.0 && r.numT < 40000) { r.Tick(); CHECK(PwmPort::portValue == 0.0 || sensorTemperature < 75.0, "on at %.1f", (double)sensorTemperature); }
	r.ResetStats(); r.Run(600); r.CheckHolding("70C coming from 110C", 70.0, 1.0, 3.0);
	r.ResetStats(); r.Run(3600); r.CheckHolding("  the next hour", 70.0, 0.3, 2.0);
}

TEST(TestSuspend)
{
	Rig r; r.Set(110.0); r.Run(1800); r.switchedOff = true; r.ResetStats();
	for (int i = 0; i < 40; ++i) { heater->Suspend(true); CHECK(PwmPort::portValue == 0.0, "on while suspended"); r.Run(2); heater->Suspend(false); r.Run(13); }
	printf("  110C suspended 2s every 15s: mean %+.2f\n", (double)(r.Mean() - 110.0));
	CHECK(fabsf(r.Mean() - 110.0) < 3.0, "mean");
}

TEST(TestSwitchOffIsImmediate)
{
	// At each power level, switch off in each of the ways
	for (int test = 0; test < 15; ++test)
	{
		const int how = test % 5, level = test/5 + 1;
		Rig r; r.Set((level == 1) ? 60.0 : 100.0); if (level != 3) { r.Run(1800); }
		for (int i = 0; i < 1000 && ToLevel(PwmPort::portValue) != level; ++i) { r.Tick(); }
		r.switchedOff = r.expectFault = true;
		CHECK(ToLevel(PwmPort::portValue) == level, "not at level %d", level);
		switch (how)
		{
		case 0: heater->SwitchOff(); break;						// also M112 and Heat::SwitchOffAllLocalFromISR when the Heat task has stalled
		case 1: heater->Suspend(true); break;
		case 2: for (float& t : r.bed.delayed) { t = 125.0; } r.bed.temperature = r.bed.plate = 125.0; r.Run(0.5); CHECK(heater->GetStatus() == HeaterStatus::fault, "no M143 fault"); break;
		case 3: sensorFails = true; r.Run(1.0); CHECK(heater->GetStatus() == HeaterStatus::fault, "no sensor fault"); break;
		case 4: r.M307(0.5); CHECK(!heater->GetModel().IsEnabled(), "model accepted"); break;
		}
		CHECK(PwmPort::portValue == 0.0, "still on, case %d level %d", how, level);
		r.Run(300);
		CHECK(PwmPort::portValue == 0.0, "came on again, case %d level %d", how, level);
	}
}

TEST(TestMonitorLimit)
{
	{	// A setpoint at the M143 limit must not trigger the monitor. The temperature stays 2C below it.
		Rig r; r.Set(119.5); r.Run(1800); r.ResetStats(); r.Run(1800);
		printf("  119.5C with the limit at 120C: mean %.2f, highest %.2f\n", (double)r.Mean(), (double)r.maxT);
		CHECK(r.maxT < 120.0 && fabsf(r.Mean() - 118.0) < 0.3, "%.2f", (double)r.maxT);
		// A monitor that switches off for a while (A2)
		String<StringLength256> reply;
		GCodeBuffer m143; m143.params = {{'P', 1}, {'S', 118}, {'A', 2}, {'T', 3}};
		heater->ConfigureMonitor(m143, reply.GetRef());
		r.switchedOff = true; r.Run(1800);
	}
	// Stronger heaters overshoot more. Close below the setpoint there must be no fault because of a slow temperature rise. Tick checks for faults.
	for (float power : { 1.0f, 1.3f, 1.6f })
	{
		float highest = 0.0;
		for (float start : { 20.0f, 60.0f, 90.0f, 105.0f, 110.0f, 115.0f })
		{
			for (float target : { 117.0f, 118.5f, 119.5f }) { Rig r(1760.0, true, start); r.bed.heatingRate *= power; r.Set(target); r.Run(900); highest = std::max(highest, r.maxT); }
		}
		printf("  power %.0f%%, different starts and setpoints: highest %.2f\n", (double)(power * 100), (double)highest);
	}
}

TEST(TestNoFalseFaults)
{
	// Starts and setpoints all over the range with beds that fit the model more or less well. Tick checks for faults.
	for (float power : { 0.85f, 1.0f, 1.4f })
	{
		for (float loss : { 0.6f, 1.0f, 1.4f })
		{
			for (float start : { 20.0f, 50.0f, 80.0f, 100.0f })
			{
				for (float rise = 1.0; rise < 40.0 && start + rise <= 115.0; rise += 1.5)
				{
					Rig r(1760.0, true, start); r.bed.heatingRate *= power; r.bed.coolingRate *= loss; r.Set(start + rise); r.Run(900);
					CHECK(fabsf(sensorTemperature - start - rise) < 3.0, "%.1f at %.1f", (double)sensorTemperature, (double)(start + rise));
				}
			}
		}
	}
}

TEST(TestFaultDetection)
{
	// The mat fails while heating up, and while holding
	for (bool holding : { false, true })
	{
		Rig r; r.Set(110.0); r.Run((holding) ? 1800 : 60); r.expectFault = true;
		CHECK(faultText.empty(), "%s", faultText.c_str());
		r.bed.heatingRate = 0.0; const uint32_t t0 = now;
		while (faultText.empty() && now - t0 < 3600000) { r.Tick(); }
		printf("  failed mat detected after %us while %s (%s)\n", (now - t0)/1000, (holding) ? "holding" : "heating", faultText.c_str());
		CHECK(!faultText.empty() && now - t0 < ((holding) ? 300000 : 60000), "too late");
		CHECK(PwmPort::portValue == 0.0, "still on");
	}
}

TEST(TestTuning)
{
	Rig r(1760.0, false); String<StringLength256> reply; FansBitmap fans;
	GCodeBuffer half; half.params = {{'S', 80}, {'P', 0.5}};
	CHECK(static_cast<Heater *>(heater)->StartAutoTune(half, reply.GetRef(), fans) == GCodeResult::error, "half PWM accepted");
	GCodeBuffer gb; gb.params = {{'S', 80}, {'Y', 3}};
	r.tuning = true;
	CHECK(static_cast<Heater *>(heater)->StartAutoTune(gb, reply.GetRef(), fans) == GCodeResult::ok, "%s", reply.c_str());
	while (heater->GetStatus() == HeaterStatus::tuning && r.numT < 40000) { r.Tick(); }
	printf("  tuned after %us: heating rate %.3f, dead time %.2f\n", r.numT/4, (double)heater->GetModel().GetHeatingRate(), (double)heater->GetModel().GetDeadTime());
	CHECK(fabsf(heater->GetModel().GetHeatingRate() - 0.25) < 0.05, "heating rate");
	r.tuning = false; HeatUpAndHold(r, 85.0, "after tuning");
}

static std::string Details(const LocalHeater& h) { String<StringLength256> reply; h.ReportDetails(reply.GetRef()); return reply.c_str(); }

TEST(TestReplies)
{
	Rig r; r.Set(60.0); r.Run(1800);
	const std::string details = Details(*heater);
	printf("  %s\n", details.c_str());
	CHECK(details.find("mains phase 1, voltage change 1.33% (all heaters on this phase 1.33%, limit 1.35%), power level ") != std::string::npos, "%s", details.c_str());
	String<StringLength256> reply;
	CHECK(PwmPort::portFrequency == 0, "the port has a PWM frequency");
	CHECK(heater->SetPwmFrequency(100, reply.GetRef()) == GCodeResult::error && PwmPort::portFrequency == 0, "Q accepted");
	CHECK(r.M307(1.0, 1.0) == GCodeResult::error, "reverse control accepted");
}

TEST(TestPower)
{
	// A heater without W or with little power uses PWM as before
	const struct { float power; bool steps; } cases[] = { { 0, false }, { 40, false }, { 199, false }, { 200, true }, { 880, true }, { 1785, true } };
	for (const auto& c : cases)
	{
		String<StringLength256> reply;
		LocalHeater h(0, W({ c.power }));
		CHECK(h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef()) == GCodeResult::ok, "%.0fW: %s", (double)c.power, reply.c_str());
		CHECK((PwmPort::portFrequency == 0) == c.steps, "%.0fW: frequency %u", (double)c.power, (unsigned int)PwmPort::portFrequency);
		CHECK((Details(h).find("power level") != std::string::npos) == c.steps, "%.0fW: %s", (double)c.power, Details(h).c_str());
		CHECK((h.SetPwmFrequency(100, reply.GetRef()) == GCodeResult::ok) != c.steps, "%.0fW: Q", (double)c.power);
	}
	// A pin that can't produce 33.33Hz is refused only if the heater needs it
	PwmPort::slowPin = true;
	for (float power : { 40.0f, 1760.0f })
	{
		String<StringLength256> reply;
		LocalHeater h(0, W({ power }));
		CHECK((h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef()) == GCodeResult::ok) == (power < 200.0), "%.0fW on a slow pin: %s", (double)power, reply.c_str());
	}
	PwmPort::slowPin = false;
}

TEST(TestMainsParameters)
{
	const struct { std::vector<float> w; const char *text; } good[] =
	{
		{ { 1760, 230, 0.4, 1 }, "phase 1, voltage change 1.33%" }, { { 1760, 230, 0.3 }, "phase 1, voltage change 1.00%" },
		{ { 1760, 400, 0.48, 12 }, "phase 12, voltage change 0.53%" }, { { 1760, 230, 0.4, 31 }, "phase 13, voltage change 1.33%" },
		{ { 1760, 240, 0.4, 3 }, "phase 3, voltage change 1.22%" },
	};
	for (const auto& g : good)
	{
		String<StringLength256> reply;
		LocalHeater h(0, W(g.w));
		CHECK(h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef()) == GCodeResult::ok, "%s", reply.c_str());
		CHECK(Details(h).find(g.text) != std::string::npos, "wanted %s: %s", g.text, Details(h).c_str());
	}
	const std::vector<float> bad[] = { { -1 }, { 1760, 120 }, { 1760, 500 }, { 1760, 230, 0 }, { 1760, 230, 3 }, { 1760, 230, 0.4, 0 }, { 1760, 230, 0.4, 4 },
										{ 1760, 230, 0.4, 11 }, { 1760, 230, 0.4, 20 }, { 1760, 230, 0.4, 1.5 }, { 1760, 230, 0.4, -1 }, { 1760, 230, 0.4, 42 }, { 1760, 230, 0.4, 1, 1 } };
	for (const auto& b : bad)
	{
		bool thrown = false;
		try { (void)W(b); } catch (const GCodeException&) { thrown = true; }
		CHECK(thrown, "accepted W%.1f... with %zu values", (double)b[0], b.size());
	}
	{ String<StringLength256> reply; LocalHeater h(0, W({ 1800 })); CHECK(h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef()) == GCodeResult::error, "1800W accepted"); }
}

// A heater with its own bed, for the tests with more than one
struct Load
{
	LocalHeater h;
	Bed bed;
	OutputCheck check;
	float reading = 20.0, sumT = 0.0;
	uint32_t numT = 0;
	GCodeResult result;

	explicit Load(std::vector<float> w) : h(0, W(w))
	{
		String<StringLength256> reply;
		result = h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef());
		h.SetAsBedHeater();
		GCodeBuffer gb; gb.params = {{'R', 0.25}, {'K', 0.1}, {'D', 3.0}, {'E', 1.35}, {'S', 1.0}, {'B', 0}};
		h.SetOrReportModel(0, gb, reply.GetRef());
	}
	void Tick()
	{
		sensorTemperature = reading;
		h.Spin();
		check.Check(PwmPort::portValue, false, false);								// Spin has written it
		bed.Step(PwmPort::portValue);
		reading = sensorTemperature; sumT += reading; ++numT;
	}
};

TEST(TestPhases)
{
	faultText.clear(); sensorFails = false;
	const auto has = [](const Load& l, const char *text) { const std::string d = Details(l.h); CHECK(d.find(text) != std::string::npos, "wanted %s: %s", text, d.c_str()); };
	{
		Load a({ 880, 230, 0.4, 2 });
		has(a, "phase 2, voltage change 0.67% (all heaters on this phase 0.67%");
		{
			Load b({ 800, 230, 0.4, 2 });
			has(a, "change 0.67% (all heaters on this phase 1.27%"); has(b, "change 0.60% (all heaters on this phase 1.27%");
			now += 10000000;
			String<StringLength256> reply;
			for (Load *l : { &a, &b }) { l->Tick(); l->h.SetTemperature(85.0, true); l->h.SetActiveOrStandby(true, reply.GetRef()); }
			for (int i = 0; i < 4 * 5400; ++i) { now += 250; for (Load *l : { &a, &b }) { l->Tick(); if (i == 4 * 1800) { l->sumT = 0.0; l->numT = 0; } } }
			for (Load *l : { &a, &b }) { CHECK(fabsf(l->sumT/l->numT - 85.0) <= 0.3, "mean %.2f", (double)(l->sumT/l->numT)); }
			CHECK(faultText.empty(), "%s", faultText.c_str());
		}
		has(a, "all heaters on this phase 0.67%");									// the other has been deleted
		Load c({ 1760, 230, 0.4, 1 });
		has(a, "all heaters on this phase 0.67%"); has(c, "all heaters on this phase 1.33%");
	}
	{	// A heater between two phases loads both
		Load a({ 400, 230, 0.4, 1 }), b({ 500, 230, 0.4, 2 }), c({ 1760, 400, 0.48, 12 });
		has(a, "phase 1, voltage change 0.30% (all heaters on this phase 0.83%"); has(b, "phase 2, voltage change 0.38% (all heaters on this phase 0.91%"); has(c, "phase 12, voltage change 0.53% (all heaters on this phase 0.91%");
	}
	{	// Too much for one phase: the second is refused, the first works alone when it has gone. A small heater isn't counted.
		Load a({ 1760 });
		{ Load b({ 500 }); CHECK(b.result == GCodeResult::error, "accepted"); }
		{ Load b({ 1760, 230, 0.4, 2 }); CHECK(b.result == GCodeResult::ok, "other phase refused"); }
		{ Load b({ 150 }); CHECK(b.result == GCodeResult::ok, "small heater refused"); }
		has(a, "all heaters on this phase 1.33%");
	}
}

// Write the power level of every 250ms to a file for flicker.py. Without more arguments: an hour each at 60, 80, 90 and 110C in air of 20C.
// With them: 'target' for 'hours', starting with everything at 'room', while the air around the bed warms up towards 'chamber' with a time constant of one hour.
static int WriteTrace(int argc, char **argv)
{
	const float target = (argc > 3) ? atof(argv[3]) : 0.0, room = (argc > 4) ? atof(argv[4]) : 20.0, chamber = (argc > 5) ? atof(argv[5]) : room, hours = (argc > 6) ? atof(argv[6]) : 4.0;
	Rig r(1760.0, true, (argc > 3) ? room : 50.0);
	r.bed.ambient = room;
	trace = fopen(argv[2], "w");
	if (trace == nullptr) { perror(argv[2]); return 1; }
	if (argc > 3)
	{
		r.Set(target);
		for (int i = 0; i < hours * 14400; ++i)
		{
			r.bed.ambient = room + (chamber - room) * (1.0 - expf(-i/14400.0));
			if (i % 7200 == 0) { r.ResetStats(); }
			r.Tick();
			if (i % 7200 == 7199)
			{
				printf("%3.1fh: air %.0fC, mean %.2fC, %.2f to %.2f, power %.3f\n", (double)((i + 1)/14400.0), (double)r.bed.ambient, (double)r.Mean(), (double)r.minT, (double)r.maxT, (double)(r.sumPwm/r.numT));
			}
		}
	}
	else
	{
		for (float t : { 60.0f, 80.0f, 90.0f, 110.0f }) { r.Set(t); r.Run(3600); }
	}
	fclose(trace); trace = nullptr;
	return (failures == 0) ? 0 : 1;
}

int main(int argc, char **argv)
{
	if (argc >= 3 && strcmp(argv[1], "trace") == 0) { return WriteTrace(argc, argv); }

	const struct { const char *name; void (*f)(); } tests[] =
	{
		{ "Hold", TestHold }, { "WrongModel", TestWrongModel }, { "OtherPowers", TestOtherPowers }, { "Disturbance", TestDisturbance },
		{ "SetpointChanges", TestSetpointChanges }, { "CoolDown", TestCoolDown }, { "Suspend", TestSuspend }, { "SwitchOffIsImmediate", TestSwitchOffIsImmediate },
		{ "MonitorLimit", TestMonitorLimit }, { "NoFalseFaults", TestNoFalseFaults }, { "FaultDetection", TestFaultDetection }, { "Tuning", TestTuning }, { "Replies", TestReplies },
		{ "Power", TestPower }, { "MainsParameters", TestMainsParameters }, { "Phases", TestPhases },
	};
	for (const auto& t : tests)
	{
		if (argc > 1 && strcmp(argv[1], t.name) != 0) { continue; }		// run only the named test
		const int before = failures;
		printf("%s\n", t.name);
		t.f();
		printf("%s %s\n", (failures == before) ? "PASS" : "FAIL", t.name);
	}
	return (failures == 0) ? 0 : 1;
}
