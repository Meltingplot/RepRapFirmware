// Host test of the stepped power of a mains heater (M950 H C W), see README.md. Every scenario runs the real LocalHeater::Spin once per 250ms
// against a simulated bed and checks that the power is always 0, 1/3, 2/3 or 1, and that there is no heater fault.

#include <deque>
#include <random>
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
bool PwmPort::pinHigh = false;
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

// 50Hz mains, the ripple that the CHX350 has on VIN, and a zero crossing relay. Times are in ms, and Tick is the tick ISR.
// Measured on 2027-01-01: 6.3 units of 100Hz, 3.5 of 50Hz, noise of 2.5, 2.1 less while the heater is on, zero crossing -0.1 to 2ms after the highest VIN.
struct Mains
{
	double frequency = 50.0, zeroCrossing = 1.0, ripple = 6.3, noise = 2.5, load = 2.1, disturbance = 0.0;
	double phase = 0.3;											// in half waves, 0 at the highest VIN
	std::mt19937 random { 1 };
	std::normal_distribution<double> normal { 0.0, 1.0 };
	bool on = false;											// true if the relay passes this half wave
	std::vector<bool> halfWaves;								// what the relay has done
	unsigned int number = 0;

	void Tick(LocalHeater *h)
	{
		const double perMs = frequency * 2.0/1000.0;
		phase += perMs;
		const double vin = 5788.0 + ripple * cos(phase * M_PI * 2.0) + 3.5 * (ripple/6.3) * cos(phase * M_PI + 1.0) + noise * normal(random) - ((on) ? load : 0.0) + disturbance;
		MainsSync& sync = reprap.GetHeat().mainsSync;
		if (sync.Tick(lrint(vin)) && h != nullptr) { sync.SetHeaterOn(h->StartHalfWave(sync.GetHalfWave())); }
		// Does the voltage cross zero before the next tick?
		const double offset = zeroCrossing * perMs;
		if (floor(phase + perMs - offset) != floor(phase - offset)) { on = PwmPort::pinHigh; halfWaves.push_back(on); }
	}
	void Run(LocalHeater *h, double seconds) { for (int i = 0; i < seconds * 1000; ++i) { Tick(h); } }
};
static Mains traceMains;

static int ToLevel(float out) { return (int)lrintf(out * 3); }

// Checks of the output that hold for every heater at all times
struct OutputCheck
{
	int level = 0;
	size_t numChanges = 0;

	void Check(float out)
	{
		const int newLevel = ToLevel(out);
		CHECK(out == (float)newLevel/3 && newLevel >= 0 && newLevel <= 3, "output %.3f", (double)out);
		numChanges += (newLevel != level);
		level = newLevel;
	}
};

struct Rig
{
	Bed bed;
	OutputCheck check;
	bool expectFault = false;
	float minT, maxT, sumT, sumSquares, sumPwm; uint32_t numT; size_t firstChange;

	explicit Rig(bool plateBed = true, float start = 20.0) : bed(plateBed)
	{
		now += 10000000;
		faultText.clear(); messages.clear(); sensorFails = false; bed.Start(start);
		PwmPort::portValue = 0.0; PwmPort::pinHigh = false;
		String<StringLength256> reply;
		heater = new LocalHeater(0, true);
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
		const bool pinHigh = PwmPort::pinHigh;
		int numOn = 0;
		for (unsigned int i = 0; i < MainsSync::PatternLength; ++i) { heater->StartHalfWave(i); numOn += PwmPort::pinHigh; }
		const float out = PwmPort::portValue = (float)numOn/3;
		PwmPort::pinHigh = pinHigh;
		check.Check(out);
		if (trace != nullptr)
		{
			traceMains.Run(heater, 0.25);
			for (bool b : traceMains.halfWaves) { fputc((b) ? '1' : '0', trace); }
			traceMains.halfWaves.clear();
		}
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
static void HeatUpAndHold(Rig& r, float target, const char *what, float maxFirst = 3.0, float maxDeviation = 2.0)
{
	char name[80]; SafeSnprintf(name, sizeof(name), "%.0fC %s, first 10 min", (double)target, what);
	r.Set(target); r.RunUntil(target - 1.5);
	r.ResetStats(); r.Run(600); r.CheckHolding(name, target, 1.0, maxFirst);
	r.ResetStats(); r.Run(3600); r.CheckHolding("  the next hour", target, 0.3, maxDeviation);
	CHECK(fabsf(heater->GetAveragePWM() - r.sumPwm/r.numT) <= 0.17, "avgPwm %.3f", (double)heater->GetAveragePWM());
}

#define TEST(_name) static void _name()

static std::string Details(const LocalHeater& h) { String<StringLength256> reply; h.ReportDetails(reply.GetRef()); return reply.c_str(); }

TEST(TestHold)
{
	// Full power without a gap until close to the setpoint
	{
		Rig r; r.Set(110.0); r.Run(5);
		while (PwmPort::portValue == 1.0) { r.Tick(); }
		CHECK(sensorTemperature > 100.0, "gap at %.1f", (double)sensorTemperature);
	}
	{ Rig r(true, 50.0); for (float t : { 60.0f, 80.0f, 90.0f, 110.0f }) { HeatUpAndHold(r, t, "after the last"); } }	// the plate follows more slowly
	{ Rig r; HeatUpAndHold(r, 110.0, "from cold"); }
	{ Rig r; HeatUpAndHold(r, 60.0, "from cold"); }
	// Little power: a low temperature in a warm room, and a hot chamber
	{ Rig r(true, 30.0); r.bed.ambient = 30.0; HeatUpAndHold(r, 45.0, "in 30C"); }
	{ Rig r(true, 95.0); r.bed.ambient = 95.0; HeatUpAndHold(r, 110.0, "in 95C"); }
}

TEST(TestHeatUp)
{
	// Full power until just before the target, and then no long wait for the plate: within 1.5C after that, at any time of the step period
	const float steps[][2] = { { 60, 80 }, { 80, 90 }, { 90, 110 }, { 45, 60 }, { 20, 60 }, { 20, 110 } };
	for (const auto& s : steps)
	{
		float low = 99.0, high = -99.0, worstTime = 0.0;
		for (int phase = 0; phase < 20; ++phase)
		{
			Rig r; if (s[0] > 20.0) { r.Set(s[0]); } r.Run(1800 + phase);
			r.Set(s[1]); r.RunUntil(s[1] - 4.0); CHECK(r.sumPwm >= r.numT - 1, "not at full power, %.1fs", (double)((r.numT - r.sumPwm) * 0.25));
			const float firstTime = r.numT * 0.25;
			r.RunUntil(s[1] - 1.5); worstTime = std::max<float>(worstTime, firstTime + r.numT * 0.25);
			r.ResetStats(); r.Run(900); low = std::min<float>(low, r.minT - s[1]); high = std::max<float>(high, r.maxT - s[1]);
		}
		printf("  %3.0f to %3.0fC: reached after %.0fs, then %+.2f..%+.2f\n", (double)s[0], (double)s[1], (double)worstTime, (double)low, (double)high);
		CHECK(low >= -1.7 && high <= 1.5, "deviation");
	}
	// Once the heater has been off, its old holding power must not count
	{
		Rig r; r.Set(110.0); r.Run(3600); heater->SwitchOff(); r.Run(18000); r.Set(60.0); r.RunUntil(58.5);
		r.ResetStats(); r.Run(900); printf("  60C after 110C and off: %+.2f..%+.2f\n", (double)(r.minT - 60.0), (double)(r.maxT - 60.0)); CHECK(r.minT >= 58.3 && r.maxT <= 61.5, "deviation");
	}
	// Off as soon as it is hot, when the plate still takes much power, and on again near the temperature that it has then
	for (float t : { 90.0f, 60.0f, 40.0f })
	{
		Rig q; q.Set(110.0); q.RunUntil(108.5); heater->SwitchOff(); while (sensorTemperature > t) { q.Tick(); }
		q.Set(t); q.ResetStats(); q.Run(900); printf("  off at 110C, on again at %.0fC: %+.2f..%+.2f\n", (double)t, (double)(q.minT - t), (double)(q.maxT - t)); CHECK(q.maxT <= t + 4.0, "too hot");	// the plate warms up the sensor too
	}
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
	{ Rig r(false); HeatUpAndHold(r, 60.0, "bed like the model"); HeatUpAndHold(r, 110.0, "bed like the model"); }
	{ Rig r(false); r.bed.coolingRate *= 1.4; HeatUpAndHold(r, 110.0, "like the model, loss 140%"); }
}

TEST(TestStability)
{
	// Two hours with more or less power and loss than the model says. Look at the second hour.
	for (float power : { 0.8f, 1.0f, 1.2f, 1.4f })
	{
		float worst = 0.0;
		for (float loss : { 0.7f, 1.0f, 1.4f })
		{
			for (float start : { 20.0f, 60.0f, 100.0f })
			{
				for (float rise : { 2.5f, 12.0f })
				{
					Rig r(true, start); r.bed.heatingRate *= power; r.bed.coolingRate *= loss; r.Set(start + rise); r.Run(3600); r.ResetStats(); r.Run(3600);
					worst = std::max<float>(worst, std::max<float>(r.maxT - start - rise, start + rise - r.minT));
				}
			}
		}
		printf("  power %.0f%%: deviation up to %.2f\n", (double)(power * 100.0), (double)worst);
		CHECK(worst <= 1.2, "not stable");
	}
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
	for (int i = 0; i < 60; ++i) { heater->SwitchOff(); r.Tick(); r.Set(80.0); r.Run(i % 9); }
}

TEST(TestCoolDown)
{
	// To a lower setpoint: off after at most two step periods, then hold without going far below it
	Rig r; r.Set(110.0); r.Run(3600); r.Set(70.0);
	r.ResetStats(); while (sensorTemperature > 71.0 && r.numT < 40000) { r.Tick(); CHECK(PwmPort::portValue == 0.0 || r.numT <= 80 || sensorTemperature < 75.0, "on at %.1f", (double)sensorTemperature); }
	r.ResetStats(); r.Run(600); r.CheckHolding("70C coming from 110C", 70.0, 1.0, 3.0);
	r.ResetStats(); r.Run(3600); r.CheckHolding("  the next hour", 70.0, 0.3, 2.0);
}

TEST(TestSuspend)
{
	Rig r; r.Set(110.0); r.Run(1800); r.ResetStats();
	for (int i = 0; i < 40; ++i) { heater->Suspend(true); CHECK(PwmPort::portValue == 0.0, "on while suspended"); r.Run(2); heater->Suspend(false); r.Run(13); }
	printf("  110C suspended 2s every 15s: mean %+.2f\n", (double)(r.Mean() - 110.0));
	CHECK(fabsf(r.Mean() - 110.0) < 3.0, "mean");
}

TEST(TestSwitchOffIsImmediate)
{
	// At each power level, switch off in each of the ways
	for (int test = 0; test < 12; ++test)
	{
		const int how = test % 4, level = test/4 + 1;
		Rig r; r.Set((level == 1) ? 60.0 : 100.0); if (level != 3) { r.Run(1800); }
		for (int i = 0; i < 1000 && ToLevel(PwmPort::portValue) != level; ++i) { r.Tick(); }
		r.expectFault = true;
		CHECK(ToLevel(PwmPort::portValue) == level, "not at level %d", level);
		switch (how)
		{
		case 0: heater->SwitchOff(); break;						// also M112 and Heat::SwitchOffAllLocalFromISR when the Heat task has stalled
		case 1: heater->Suspend(true); break;
		case 2: for (float& t : r.bed.delayed) { t = 125.0; } r.bed.temperature = r.bed.plate = 125.0; r.Run(0.5); CHECK(heater->GetStatus() == HeaterStatus::fault, "no M143 fault"); break;
		case 3: sensorFails = true; r.Run(1.0); CHECK(heater->GetStatus() == HeaterStatus::fault, "no sensor fault"); break;
		}
		CHECK(PwmPort::portValue == 0.0, "still on, case %d level %d", how, level);
		for (unsigned int i = 0; i < 6; ++i) { heater->StartHalfWave(i % 3); CHECK(!PwmPort::pinHigh, "the tick ISR turned it on"); }
		r.Run(300);
		CHECK(PwmPort::portValue == 0.0, "came on again, case %d level %d", how, level);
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
					Rig r(true, start); r.bed.heatingRate *= power; r.bed.coolingRate *= loss; r.Set(start + rise); r.Run(900);
					CHECK(fabsf(sensorTemperature - start - rise) < 3.5, "%.1f at %.1f", (double)sensorTemperature, (double)(start + rise));
				}
			}
		}
	}
}

TEST(TestFaultDetection)
{
	// The mat fails while heating up, and while holding, also if M307 S limits the power
	for (int test = 0; test < 4; ++test)
	{
		const bool holding = (test & 1) != 0;
		Rig r; r.M307((test < 2) ? 1.0 : 0.8); r.Set(110.0); r.Run((holding) ? 1800 : 60); r.expectFault = true;
		CHECK(faultText.empty(), "%s", faultText.c_str());
		r.bed.heatingRate = 0.0; const uint32_t t0 = now;
		while (faultText.empty() && now - t0 < 3600000) { r.Tick(); }
		printf("  failed mat detected after %us while %s (%s)\n", (now - t0)/1000, (holding) ? "holding" : "heating", faultText.c_str());
		CHECK(!faultText.empty() && now - t0 < ((holding) ? 300000 : 60000), "too late");
		CHECK(PwmPort::portValue == 0.0, "still on");
	}
}

// How often the relay left the pattern of three half waves
static unsigned int CountSlips(const std::vector<bool>& h, size_t from = 0)
{
	unsigned int slips = 0;
	for (size_t i = from + 3; i < h.size(); ++i) { slips += (h[i] != h[i - 3]); }
	return slips;
}

static MainsSync& ResetSync() { return reprap.GetHeat().mainsSync = MainsSync(); }

// Run the heater at 1/3 or 2/3
static void GoToLevel(Rig& r, int level)
{
	r.Set((level == 1) ? 60.0 : 100.0); r.Run(1800);
	for (int i = 0; i < 1000 && ToLevel(PwmPort::portValue) != level; ++i) { r.Tick(); }
	CHECK(ToLevel(PwmPort::portValue) == level, "not at level %d", level);
}

TEST(TestMainsPattern)
{
	// At any frequency within 1.2% and any time of the zero crossing that we measured, the relay passes exactly 1 or 2 of 3 half waves once we follow the mains
	for (int level : { 1, 2 })
	{
		Rig r; GoToLevel(r, level);
		for (double f : { 49.4, 49.5, 49.75, 49.9, 50.0, 50.01, 50.1, 50.25, 50.5, 50.6 })
		{
			double slowest = 0.0; unsigned int slips = 0, slipsBefore = 0; float worst = 0.0;
			for (double z : { -0.1, 1.0, 2.0 })
			{
				for (double start = 0.05; start < 1.0; start += 0.1)
				{
					MainsSync& sync = ResetSync(); Mains m; m.frequency = f; m.zeroCrossing = z; m.phase = start; m.random.seed(level * 1000 + lrint(start * 100));
					double t = 0.0; while (!sync.IsLocked() && t < 60.0) { m.Run(heater, 0.1); t += 0.1; }
					slowest = std::max(slowest, t); CHECK(sync.IsLocked(), "not locked at %.2fHz", f);
					m.Run(heater, 0.1); const size_t n = m.halfWaves.size(); slipsBefore += CountSlips(m.halfWaves);
					m.Run(heater, 60.0); slips += CountSlips(m.halfWaves, n); worst = std::max(worst, fabsf(sync.GetMainsFrequency() - (float)f));
				}
			}
			if (level == 1) { printf("  %.2fHz: locked after at most %.1fs, then %u slips in 30 minutes, frequency within %.3fHz\n", f, slowest, slips, (double)worst); }
			CHECK(slips == 0 && slowest < 10.0 && worst < 0.03, "level %d at %.2fHz: %u slips", level, f, slips);
		}
	}
}

TEST(TestMainsChanges)
{
	Rig r; GoToLevel(r, 1);
	// The frequency moves between 49.9 and 50.1Hz within 20s or a minute, by up to 0.03Hz per second
	for (double period : { 20.0, 60.0 })
	{
		MainsSync& sync = ResetSync(); Mains m; m.Run(heater, 20.0); const size_t n = m.halfWaves.size();
		for (int i = 0; i < 600000; ++i) { m.frequency = 50.0 + 0.1 * sin(i * 0.001 * M_PI * 2.0/period); m.Tick(heater); }
		printf("  49.9 to 50.1Hz and back every %.0fs: %u slips in 10 minutes\n", period, CountSlips(m.halfWaves, n)); CHECK(sync.IsLocked() && CountSlips(m.halfWaves, n) == 0, "slips");
	}
	// Load changes move VIN by 0.25V (60 units) at random times, 1 to 20 times per second
	for (double rate : { 1.0, 5.0, 20.0, 100.0 })
	{
		ResetSync(); Mains m; m.Run(heater, 20.0); const size_t n = m.halfWaves.size(); unsigned int unlocked = 0; std::uniform_real_distribution<double> u(0.0, 1.0);
		for (int i = 0; i < 1800000; ++i) { if (u(m.random) < rate/1000.0) { m.disturbance = (m.disturbance == 0.0) ? -60.0 : 0.0; } m.Tick(heater); unlocked += !reprap.GetHeat().mainsSync.IsLocked(); }
		printf("  VIN jumps by 0.25V %.0f times per second: %u slips in 30 minutes, unlocked %.1f%% of the time\n", rate, CountSlips(m.halfWaves, n), unlocked/18000.0);
		CHECK(CountSlips(m.halfWaves, n) <= ((rate > 50.0) ? 100 : 0), "slips");		// the last case is as bad as noise
	}
}

TEST(TestMainsSignalLost)
{
	Rig r; GoToLevel(r, 1);
	// Noise without ripple must not lock: the pattern has 33.333Hz then, as with a timer
	{
		MainsSync& sync = ResetSync(); Mains m; m.ripple = 0.0; unsigned int lockedTicks = 0;
		for (int i = 0; i < 36000000; ++i) { m.Tick(heater); lockedTicks += sync.IsLocked(); }
		printf("  10 hours of noise: locked for %ums, %u slips at 50Hz\n", lockedTicks, CountSlips(m.halfWaves)); CHECK(lockedTicks == 0 && CountSlips(m.halfWaves) <= 2, "locked to noise");
	}
	// The ripple goes away and comes back. The heater keeps its power.
	{
		MainsSync& sync = ResetSync(); Mains m; m.frequency = 50.1; m.Run(heater, 20.0); CHECK(sync.IsLocked(), "not locked");
		m.ripple = 0.0; m.Run(heater, 20.0); CHECK(!sync.IsLocked(), "still locked");
		m.halfWaves.clear(); m.Run(heater, 60.0); size_t on = 0; for (bool b : m.halfWaves) { on += b; } CHECK(labs((long)on * 3 - (long)m.halfWaves.size()) < 60, "power %zu of %zu", on, m.halfWaves.size());
		m.ripple = 6.3; m.Run(heater, 10.0); CHECK(sync.IsLocked(), "not locked again"); m.halfWaves.clear(); m.Run(heater, 60.0); CHECK(CountSlips(m.halfWaves) == 0, "slips");
	}
	// The frequency is far outside for 10 minutes, also from the start, and comes back at once. Follow the mains again without help.
	for (double f : { 47.0, 48.0, 48.5, 49.0, 49.1, 49.2, 49.3, 50.7, 50.8, 50.9, 51.0, 51.5, 52.0 })
	{
		double slowest = 0.0; unsigned int slips = 0;
		for (unsigned int seed = 1; seed <= 20; ++seed)
		{
			MainsSync& sync = ResetSync(); Mains m; m.frequency = f; m.random.seed(seed); m.phase = seed * 0.05; m.Run(heater, 600.0 + seed * 0.1);
			m.frequency = 50.0; double t = 0.0; while ((!sync.IsLocked() || fabsf(sync.GetMainsFrequency() - 50.0) > 0.02) && t < 60.0) { m.Run(heater, 0.1); t += 0.1; }
			slowest = std::max(slowest, t); m.Run(heater, 1.0); m.halfWaves.clear(); m.Run(heater, 60.0); slips += CountSlips(m.halfWaves);
		}
		printf("  %.1fHz, then 50Hz: follows the mains again after at most %.1fs, then %u slips in 20 minutes\n", f, slowest, slips);
		CHECK(slowest < 15.0 && slips == 0, "no recovery");
	}
	// 60Hz mains: never lock
	{ MainsSync& sync = ResetSync(); Mains m; m.frequency = 60.0; for (int i = 0; i < 3600000; ++i) { m.Tick(heater); CHECK(!sync.IsLocked(), "locked to 60Hz"); if (sync.IsLocked()) { break; } } }
}

// The step period gets longer when the mains are slower, and the control stays stable
TEST(TestPeriodFollowsMains)
{
	for (const auto& c : { std::pair<double, float>(49.5, 12.5), { 49.75, 11.25 }, { 50.0, 10.0 }, { 50.5, 7.5 } })
	{
		MainsSync& sync = ResetSync(); Mains m; m.frequency = c.first; m.Run(nullptr, 20.0); CHECK(sync.IsLocked(), "not locked");
		for (float target : { 60.0f, 110.0f })
		{
			Rig r(true, target - 10.0); r.Set(target); r.Run(3600); r.ResetStats();
			const size_t before = r.check.numChanges; r.Run(3600); const float period = 3600.0/(r.check.numChanges - before);
			printf("  %.2fHz, %.0fC: a change of the power every %.2fs, %+.2f..%+.2f\n", c.first, (double)target, (double)period, (double)(r.minT - target), (double)(r.maxT - target));
			CHECK(fabsf(period - c.second) < 0.3, "should be %.2fs", (double)c.second); CHECK(r.minT > target - 1.2 && r.maxT < target + 1.2, "not stable");
		}
	}
	ResetSync();
}

// One warning each time the mains leave 49.5 to 50.5Hz while the heater is on, as EN 50160 wants them
TEST(TestMainsWarning)
{
	Rig r; r.Set(60.0); MainsSync& sync = ResetSync(); Mains m;
	for (const auto& c : { std::pair<double, const char *>(50.0, ""), { 49.5, "" }, { 50.5, "" }, { 50.55, "50.55Hz" }, { 50.5, "" }, { 50.55, "" }, { 50.0, "" }, { 49.42, "49.42Hz" }, { 49.3, "" }, { 50.0, "" } })
	{
		messages.clear();
		while (fabs(m.frequency - c.first) > 0.005) { m.frequency += (c.first > m.frequency) ? 0.01 : -0.01; m.Run(nullptr, 1.0); }
		m.Run(nullptr, 60.0); for (int i = 0; i < 480; ++i) { m.Run(nullptr, 0.25); r.Tick(); }
		printf("  %.2fHz: %s%s", c.first, messages.c_str(), (messages.empty()) ? "no warning\n" : "");
		CHECK((c.second[0] == 0) ? messages.empty() : messages.find(c.second) != std::string::npos && messages.find('\n') == messages.size() - 1, "should be '%s'", c.second);
	}
	CHECK(sync.IsLocked() && fabsf(sync.GetMainsFrequency() - 50.0) < 0.01, "wrong frequency"); ResetSync();
}

// The offset follows the zero crossing at 1/3 and 2/3 of the power, also with a third of the load on VIN. It is unknown without a pattern or a visible load.
TEST(TestMainsOffset)
{
	for (int level : { 1, 2 })
	{
		Rig r; GoToLevel(r, level);
		for (double f : { 49.5, 50.0, 50.5 })
		{
			for (double load : { 2.1, 0.7 })
			{
				double worst = 0.0;
				for (double z = -3.0; z <= 5.0; z += 0.5)
				{
					MainsSync& sync = ResetSync(); Mains m; m.frequency = f; m.load = load; m.zeroCrossing = z; m.random.seed(level * 100 + lrint(z * 2)); m.Run(heater, 20.0);
					CHECK(!sync.IsOffsetValid(), "offset after 20s"); m.Run(heater, 30.0);
					CHECK(sync.IsOffsetValid(), "no offset for %.1fms at level %d, %.1fHz, load %.1f", z, level, f, load); worst = std::max(worst, fabs(sync.GetOffset() - z));
				}
				printf("  level %d at %.1fHz, load %.1f: offset within %.2fms\n", level, f, load, worst); CHECK(worst < ((load > 1.0) ? 0.45 : 1.2), "off by %.2fms", worst);
			}
		}
		// No load on VIN for an hour, then the load, then no mains
		MainsSync& sync = ResetSync(); Mains m; m.load = 0.0;
		unsigned int valid = 0; for (int i = 0; i < 3600; ++i) { m.Run(heater, 1.0); valid += sync.IsOffsetValid(); }
		CHECK(valid == 0, "offset of %.2fms from noise", (double)sync.GetOffset());
		m.load = 2.1; m.Run(heater, 65.0); CHECK(sync.IsOffsetValid(), "no offset"); m.ripple = 0.0; m.Run(heater, 120.0); CHECK(!sync.IsOffsetValid(), "offset without mains");
	}
	// Full power has no pattern
	{ Rig r; MainsSync& sync = ResetSync(); Mains m; r.Set(110.0); r.Run(20); CHECK(ToLevel(PwmPort::portValue) == 3, "not at full power"); m.Run(heater, 120.0); CHECK(sync.IsLocked() && !sync.IsOffsetValid(), "offset at full power"); }

	// One warning if the zero crossing is near the time when the port changes, none for the CHX350
	for (const auto& c : { std::pair<double, bool>(1.5, false), { 4.0, true }, { -3.2, true } })
	{
		Rig r; r.Set(60.0); ResetSync(); Mains m; m.zeroCrossing = c.first; messages.clear();
		unsigned int valid = 0; for (int i = 0; i < 4 * 1800; ++i) { m.Run(heater, 0.25); r.Tick(); valid += reprap.GetHeat().mainsSync.IsOffsetValid(); }
		const size_t first = messages.find("Mains offset"); printf("  %.1fms: %s", c.first, (messages.empty()) ? "no warning\n" : messages.c_str());
		CHECK(c.second || valid > 4 * 1500, "offset for only %us of 1800s while the heater changes between 0 and 1/3", valid/4);		// most windows have no pattern then
		CHECK((first != std::string::npos) == c.second && (!c.second || messages.find("Mains offset", first + 1) == std::string::npos), "wrong warnings '%s'", messages.c_str());
	}
	ResetSync();
}

// VIN as recorded on the CHX350 every 1ms for 4.1 seconds while holding 60C at 1/3, see vin-recorded.txt
TEST(TestRecordedVin)
{
	FILE * const f = fopen("vin-recorded.txt", "r"); CHECK(f != nullptr, "no vin-recorded.txt"); if (f == nullptr) { return; }
	MainsSync sync; int v, n = 0, lockedAt = 0;
	while (fscanf(f, "%d", &v) == 1) { sync.Tick(v); ++n; if (sync.IsLocked() && lockedAt == 0) { lockedAt = n; } }
	fclose(f);
	printf("  locked after %dms of %d, %.3fHz\n", lockedAt, n, (double)sync.GetMainsFrequency());
	CHECK(lockedAt != 0 && fabsf(sync.GetMainsFrequency() - 50.007) < 0.02, "wrong frequency");
}

TEST(TestTuning)
{
	Rig r(false); String<StringLength256> reply; FansBitmap fans;
	GCodeBuffer gb; gb.params = {{'S', 80}, {'Y', 3}, {'P', 1.0}};
	CHECK(static_cast<Heater *>(heater)->StartAutoTune(gb, reply.GetRef(), fans) == GCodeResult::ok, "%s", reply.c_str());
	while (heater->GetStatus() == HeaterStatus::tuning && r.numT < 40000) { r.Tick(); }
	printf("  tuned after %us: heating rate %.3f, dead time %.2f\n", r.numT/4, (double)heater->GetModel().GetHeatingRate(), (double)heater->GetModel().GetDeadTime());
	CHECK(fabsf(heater->GetModel().GetHeatingRate() - 0.25) < 0.05, "heating rate");
	HeatUpAndHold(r, 85.0, "after tuning");
}

TEST(TestReplies)
{
	Rig r; r.Set(60.0); r.Run(1800);
	const std::string details = Details(*heater);
	printf("  %s\n", details.c_str());
	CHECK(details.find("out7 power in steps of 1/3") != std::string::npos, "%s", details.c_str());
	String<StringLength256> reply;
	CHECK(PwmPort::portFrequency == 0, "the port has a PWM frequency");
	(void)heater->SetPwmFrequency(100, reply.GetRef()); CHECK(PwmPort::portFrequency == 0, "Q has an effect");
	// Without W the heater uses PWM as before
	LocalHeater h(1);
	h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef());
	CHECK(PwmPort::portFrequency == 250 && h.SetPwmFrequency(100, reply.GetRef()) == GCodeResult::ok && PwmPort::portFrequency == 100, "PWM changed");
	CHECK(Details(h).find("steps") == std::string::npos, "%s", Details(h).c_str());
	// A pin with a timer can't produce a low frequency
	LocalHeater h17(2), h18(3);
	CHECK(h17.ConfigurePortAndSensor("out7", 17, 0, -1, reply.GetRef()) == GCodeResult::warning && h18.ConfigurePortAndSensor("out7", 18, 0, -1, reply.GetRef()) == GCodeResult::ok, "%s", reply.c_str());
}

// Write what the relay does in every half wave of the mains, 0 or 1, to a file for flicker.py: trace <file> <Hz> <ripple of VIN, 6.3 as measured or 0> ...
// Without more arguments: an hour each at 60, 80, 90 and 110C in air of 20C. With them: 'target' for 'hours', starting with everything at 'room', while the air around the bed warms up towards 'chamber' with a time constant of one hour.
static int WriteTrace(int argc, char **argv)
{
	traceMains.frequency = atof(argv[3]); traceMains.ripple = atof(argv[4]);
	const float target = (argc > 5) ? atof(argv[5]) : 0.0, room = (argc > 6) ? atof(argv[6]) : 20.0, chamber = (argc > 7) ? atof(argv[7]) : room, hours = (argc > 8) ? atof(argv[8]) : 4.0;
	Rig r(true, (argc > 5) ? room : 50.0);
	r.bed.ambient = room;
	trace = fopen(argv[2], "w");
	if (trace == nullptr) { perror(argv[2]); return 1; }
	if (argc > 5)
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
	if (argc >= 5 && strcmp(argv[1], "trace") == 0) { return WriteTrace(argc, argv); }

	const struct { const char *name; void (*f)(); } tests[] =
	{
		{ "Hold", TestHold }, { "HeatUp", TestHeatUp }, { "WrongModel", TestWrongModel }, { "Stability", TestStability }, { "Disturbance", TestDisturbance }, { "SetpointChanges", TestSetpointChanges }, { "CoolDown", TestCoolDown },
		{ "Suspend", TestSuspend }, { "SwitchOffIsImmediate", TestSwitchOffIsImmediate }, { "NoFalseFaults", TestNoFalseFaults }, { "FaultDetection", TestFaultDetection },
		{ "MainsPattern", TestMainsPattern }, { "MainsChanges", TestMainsChanges }, { "MainsSignalLost", TestMainsSignalLost }, { "PeriodFollowsMains", TestPeriodFollowsMains }, { "MainsWarning", TestMainsWarning }, { "MainsOffset", TestMainsOffset }, { "RecordedVin", TestRecordedVin },
		{ "Tuning", TestTuning }, { "Replies", TestReplies },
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
