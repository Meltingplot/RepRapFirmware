// Host test of slow heater switching (M950 H C W), see README.md. Every scenario runs the real LocalHeater::Spin once per 250ms
// against a simulated bed and checks the requirements that hold at all times: at most 9 switch-ons in any 600s, no on or off phase
// below 2s, output only 0 or 1, no heater fault.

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

// The bed of the CHX350: first order with dead time, 'M307 H0 R0.25 K0.1:0.000 D3.00 E1.35 S1.00 B0' unless a test changes it
struct Bed
{
	float heatingRate = 0.25, coolingRate = 0.1, ambient = 20.0, temperature = 20.0;
	std::deque<float> delayed = std::deque<float>(12, 20.0);

	void Step(float pwm)
	{
		const float rise = (temperature - ambient) * 0.01;
		temperature += 0.25 * (pwm * heatingRate - coolingRate * copysignf(powf(fabsf(rise), 1.35), rise));
		delayed.push_back(temperature);
		sensorTemperature = lrintf(delayed.front() * 50.0) * 0.02;		// resolution of the reading
		delayed.pop_front();
	}
};

struct Rig
{
	Bed bed;
	std::vector<uint32_t> ons;
	uint32_t lastEdge = 0;
	uint32_t maxOnsPerWindow;
	float lastOutput = 0.0;
	bool expectFault = false;
	bool checkOnTime = true;									// false while the test itself switches the heater off, which it does up to one tick before the edge is seen here
	bool tuning = false;
	float minT, maxT, sumT, sumPwm; uint32_t numT;

	explicit Rig(float power = 1760.0, uint32_t maxOns = 9) : maxOnsPerWindow(maxOns)
	{
		now += 10000000; lastEdge = now - 10000000;
		faultText.clear(); messages.clear(); sensorFails = false; sensorTemperature = 20.0;
		PwmPort::portValue = 0.0;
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

	GCodeResult M307(float maxPwm, float inverted = 0)
	{
		String<StringLength256> reply;
		GCodeBuffer gb; gb.params = {{'R', 0.25}, {'K', 0.1}, {'D', 3.0}, {'E', 1.35}, {'S', maxPwm}, {'B', 0}, {'I', inverted}};
		return heater->SetOrReportModel(0, gb, reply.GetRef());
	}
	void Set(float t)
	{
		String<StringLength256> reply;
		heater->SetTemperature(t, true);
		CHECK(Succeeded(heater->SetActiveOrStandby(true, reply.GetRef())), "%s", reply.c_str());
	}
	void ResetStats() { minT = 1000.0; maxT = -1000.0; sumT = sumPwm = 0.0; numT = 0; }
	float Mean() const { return sumT/numT; }

	void Tick()
	{
		now += 250;
		heater->Spin();
		const float out = PwmPort::portValue;
		CHECK(out == 0.0 || out == 1.0, "output %.3f", (double)out);
		if (out != lastOutput)
		{
			CHECK(tuning || now - lastEdge >= (checkOnTime ? 2000 : 1750) || (out == 0.0 && !checkOnTime), "phase of %u ms", now - lastEdge);
			lastEdge = now;
			if (out > 0.0)
			{
				ons.push_back(now);
				size_t n = 0;
				for (uint32_t t : ons) { n += (now - t < 600000); }
				CHECK(tuning || n <= maxOnsPerWindow, "%zu switch-ons in 600s", n);
			}
			lastOutput = out;
		}
		CHECK(expectFault || faultText.empty(), "fault: %s", faultText.c_str());
		if (!expectFault) { faultText.clear(); }
		bed.Step(out);
		minT = std::min(minT, sensorTemperature); maxT = std::max(maxT, sensorTemperature);
		sumT += sensorTemperature; sumPwm += out; ++numT;
	}
	void Run(float seconds) { for (int i = 0; i < seconds * 4; ++i) { Tick(); } }
	// The estimate of the handover: Plt of the bed alone, from the switchings of two hours
	float Plt(uint32_t start) const
	{
		double sum = 0.0;
		const double tf = 2.3 * pow(0.4 * 1760/(230.0 * 230.0) * 100.0, 3.2);
		for (int i = 0; i < 12; ++i)
		{
			size_t n = 0;
			for (uint32_t t : ons) { n += (t - start) / 600000 == (uint32_t)i && t >= start; }
			sum += pow(2 * n * tf/600, 3/3.2);
		}
		return cbrt(sum/12);
	}
};

static void Report(const char *name, const Rig& r, float target)
{
	printf("  %-34s mean %+.2f  ripple %+.2f..%+.2f  duty %.3f\n", name, (double)(r.Mean() - target), (double)(r.minT - target), (double)(r.maxT - target), (double)(r.sumPwm/r.numT));
}

static void HeatUpAndHold(float target, float power, float loss, float maxOvershoot, float maxMeanError)
{
	Rig r;
	r.bed.heatingRate *= power; r.bed.coolingRate *= loss;
	r.Set(target);
	// Heating up: on without a gap until close to the setpoint
	do { r.Tick(); CHECK(PwmPort::portValue == 1.0 || sensorTemperature > target - 3.0, "gap at %.1f", (double)sensorTemperature); } while (PwmPort::portValue == 1.0 && r.numT < 20000);
	r.Run(1200);
	const float overshoot = r.maxT - target;
	CHECK(overshoot <= maxOvershoot, "overshoot %.2f", (double)overshoot);
	r.ResetStats();
	const uint32_t start = now;
	r.Run(7200);
	char name[80]; SafeSnprintf(name, sizeof(name), "%.0fC power %.0f%% loss %.0f%%", (double)target, (double)(power * 100), (double)(loss * 100));
	Report(name, r, target);
	printf("    overshoot after heating up %.2f, estimated Plt %.3f\n", (double)overshoot, (double)r.Plt(start));
	CHECK(fabsf(r.Mean() - target) <= maxMeanError, "mean %.2f", (double)r.Mean());
	CHECK(r.minT >= target - 2.5 && r.maxT <= target + 2.5, "ripple");
	CHECK(r.Plt(start) <= 0.65, "Plt");
	CHECK(fabsf(heater->GetMeanTemperature() - target) <= 1.0, "mean reported %.2f", (double)heater->GetMeanTemperature());
	CHECK(fabsf(heater->GetAveragePWM() - r.sumPwm/r.numT) <= 0.05, "avgPwm %.3f", (double)heater->GetAveragePWM());
}

#define TEST(_name) static void _name()

TEST(TestHold)
{
	for (float t : { 60.0f, 85.0f, 110.0f }) { HeatUpAndHold(t, 1.0, 1.0, 5.0, 0.5); }
}

TEST(TestWrongModel)
{
	HeatUpAndHold(110.0, 1.3, 1.0, 5.0, 0.5);
	HeatUpAndHold(110.0, 1.0, 1.4, 5.0, 0.5);
	HeatUpAndHold(60.0, 1.3, 1.4, 5.0, 0.5);
}

TEST(TestOtherPeriods)
{
	{ Rig r(880.0, 83); r.Set(85.0); r.Run(1800); r.ResetStats(); r.Run(3600); Report("85C 880W", r, 85.0); CHECK(fabsf(r.Mean() - 85.0) <= 0.5, "mean"); }
	{ Rig r(300.0, 120); r.Set(60.0); r.Run(1800); r.ResetStats(); r.Run(3600); Report("60C 300W", r, 60.0); CHECK(fabsf(r.Mean() - 60.0) <= 0.5, "mean"); }
	{ // On for more than 10 minutes, then off and on at once: the pause is still at least 2s
		Rig r; r.bed.heatingRate = 0.12; r.Set(110.0); r.Run(700); CHECK(PwmPort::portValue == 1.0, "not on"); r.checkOnTime = false; heater->SwitchOff(); r.Tick(); r.Set(110.0); r.Run(60); CHECK(PwmPort::portValue == 1.0, "not on again");
	}
	{ Rig r(2100.0, 6); r.Set(60.0); r.Run(1800); r.ResetStats(); r.Run(3600); Report("60C 2100W", r, 60.0); CHECK(fabsf(r.Mean() - 60.0) <= 0.5, "mean"); }
}

TEST(TestFanDisturbance)
{
	Rig r; r.Set(110.0); r.Run(2400);
	r.bed.coolingRate *= 1.4;									// the fans go to full power
	r.ResetStats(); r.Run(900); Report("110C, loss +40% while holding", r, 110.0);
	r.ResetStats(); r.Run(3600); Report("  after 15 minutes", r, 110.0);
	CHECK(fabsf(r.Mean() - 110.0) <= 0.5, "mean");
}

TEST(TestSetpointChanges)
{
	Rig r; r.Set(60.0); r.Run(1200);
	r.checkOnTime = false;
	const float targets[] = { 70, 60, 75, 62, 80, 60, 65, 63, 85, 60 };
	for (float t : targets) { r.Set(t); r.Run(60); }
	r.Run(1200); r.ResetStats(); r.Run(1800); Report("60C after ten setpoint changes", r, 60.0);
	CHECK(fabsf(r.Mean() - 60.0) <= 0.5, "mean");

	// The same setpoint again and again must not disturb the periods or raise a fault
	const size_t before = r.ons.size();
	for (int i = 0; i < 300; ++i) { r.Set(60.0); r.Run(4); }
	CHECK(r.ons.size() - before <= 18, "%zu", r.ons.size() - before);

	// Off and on again
	for (int i = 0; i < 60; ++i) { heater->SwitchOff(); r.Tick(); r.Set(80.0); r.Run(i % 9); }
}

TEST(TestSuspend)
{
	Rig r; r.Set(110.0); r.Run(1800); r.checkOnTime = false; r.ResetStats();
	for (int i = 0; i < 40; ++i) { heater->Suspend(true); CHECK(PwmPort::portValue == 0.0, "on while suspended"); r.Run(2); heater->Suspend(false); r.Run(13); }
	Report("110C suspended 2s every 15s", r, 110.0);
}

TEST(TestSwitchOffIsImmediate)
{
	// Find an on phase, then switch off in each of the ways
	for (int how = 0; how < 5; ++how)
	{
		Rig r; r.Set(100.0); r.Run(1800);
		for (int i = 0; i < 1000 && PwmPort::portValue == 0.0; ++i) { r.Tick(); }
		r.Run(3); r.checkOnTime = false; r.expectFault = true;
		CHECK(PwmPort::portValue == 1.0, "not on");
		switch (how)
		{
		case 0: heater->SwitchOff(); break;						// also M112 and Heat::SwitchOffAllLocalFromISR when the Heat task has stalled
		case 1: heater->Suspend(true); break;
		case 2: for (float& t : r.bed.delayed) { t = 125.0; } r.bed.temperature = 125.0; r.Run(0.5); CHECK(heater->GetStatus() == HeaterStatus::fault, "no M143 fault"); break;
		case 3: sensorFails = true; r.Run(1.0); CHECK(heater->GetStatus() == HeaterStatus::fault, "no sensor fault"); break;
		case 4: r.M307(0.5); CHECK(!heater->GetModel().IsEnabled(), "model accepted"); break;
		}
		CHECK(PwmPort::portValue == 0.0, "still on, case %d", how);
		r.Run(300);
		CHECK(PwmPort::portValue == 0.0, "came on again, case %d", how);
	}
}

TEST(TestMonitorLimit)
{
	// A setpoint at the M143 limit must not trigger the monitor
	Rig r; r.Set(119.5); r.Run(1800); r.ResetStats(); r.Run(1800); Report("119.5C with the limit at 120C", r, 119.5);
	CHECK(r.maxT < 120.0, "%.2f", (double)r.maxT);
	// A monitor that switches off for a while (A2) must not use up switch-ons
	String<StringLength256> reply;
	GCodeBuffer m143; m143.params = {{'P', 1}, {'S', 118}, {'A', 2}, {'T', 3}};
	heater->ConfigureMonitor(m143, reply.GetRef());
	r.checkOnTime = false; r.Run(1800);
}

TEST(TestFaultDetection)
{
	// Mat fails while heating up, and while holding: detected as with PWM
	for (float watts : { 0.0f, 1760.0f })
	{
		{
			Rig r(watts, 10000); r.Set(110.0); r.expectFault = true; if (watts == 0.0f) { r.tuning = true; }
			for (int i = 0; i < 400; ++i) { r.Tick(); }
			r.bed.heatingRate = 0.0; const uint32_t t0 = now;
			while (faultText.empty() && now - t0 < 3600000) { r.Tick(); }
			printf("  %4.0fW: failed mat detected after %us while heating (%s)\n", (double)watts, (now - t0)/1000, faultText.c_str());
			CHECK(!faultText.empty() && now - t0 < 60000, "too late");
		}
		if (watts != 0.0)
		{
			Rig r(watts, 10000); r.Set(110.0); r.Run(1800); r.expectFault = true;
			r.bed.heatingRate = 0.0; const uint32_t t0 = now;
			while (faultText.empty() && now - t0 < 3600000) { r.Tick(); }
			printf("  %4.0fW: failed mat detected after %us while holding (%s)\n", (double)watts, (now - t0)/1000, faultText.c_str());
			CHECK(!faultText.empty() && now - t0 < 300000, "too late");
		}
	}
}

TEST(TestTuning)
{
	Rig r; String<StringLength256> reply; FansBitmap fans;
	GCodeBuffer half; half.params = {{'S', 80}, {'P', 0.5}};
	CHECK(static_cast<Heater *>(heater)->StartAutoTune(half, reply.GetRef(), fans) == GCodeResult::error, "half PWM accepted");
	GCodeBuffer gb; gb.params = {{'S', 80}, {'Y', 3}};
	r.tuning = true;
	CHECK(static_cast<Heater *>(heater)->StartAutoTune(gb, reply.GetRef(), fans) == GCodeResult::ok, "%s", reply.c_str());
	while (heater->GetStatus() == HeaterStatus::tuning && r.numT < 40000) { r.Tick(); }
	printf("  tuned after %us with %zu switch-ons: heating rate %.3f, dead time %.2f\n", r.numT/4, r.ons.size(), (double)heater->GetModel().GetHeatingRate(), (double)heater->GetModel().GetDeadTime());
	CHECK(fabsf(heater->GetModel().GetHeatingRate() - 0.25) < 0.05, "heating rate");
	// The switch-ons of tuning count afterwards
	r.tuning = false; r.Set(85.0); r.Run(3600);
	r.ResetStats(); r.Run(1800); Report("85C after tuning", r, 85.0);
}

TEST(TestReplies)
{
	Rig r; r.Set(60.0); r.Run(1800);
	String<StringLength256> reply;
	heater->ReportDetails(reply.GetRef()); printf("  %s\n", reply.c_str());
	CHECK(strstr(reply.c_str(), "period 67.1s") != nullptr && strstr(reply.c_str(), "limit 9, estimated Pst 0.58") != nullptr, "%s", reply.c_str());
	CHECK(PwmPort::portFrequency == 0, "the port has a PWM frequency");
	CHECK(heater->SetPwmFrequency(100, reply.GetRef()) == GCodeResult::error && PwmPort::portFrequency == 0, "Q accepted");
	CHECK(r.M307(1.0, 1.0) == GCodeResult::error, "reverse control accepted");
}

TEST(TestPower)
{
	// The period follows from the power. A heater without W or with little power uses PWM as before.
	const struct { float power; const char *period; } cases[] = { { 0, nullptr }, { 40, nullptr }, { 199, nullptr }, { 200, "period 5.0s" }, { 880, "period 7.3s" }, { 1760, "period 67.1s" }, { 2100, "period 118.0s" } };
	for (const auto& c : cases)
	{
		String<StringLength256> reply;
		LocalHeater h(0, W({ c.power }));
		h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef());
		h.ReportDetails(reply.GetRef());
		CHECK((PwmPort::portFrequency == 0) == (c.period != nullptr), "%.0fW: frequency %u", (double)c.power, (unsigned int)PwmPort::portFrequency);
		CHECK((c.period != nullptr) ? strstr(reply.c_str(), c.period) != nullptr : strstr(reply.c_str(), "period") == nullptr, "%.0fW: %s", (double)c.power, reply.c_str());
		CHECK((h.SetPwmFrequency(100, reply.GetRef()) == GCodeResult::ok) == (c.period == nullptr), "%.0fW: Q", (double)c.power);
	}
}

TEST(TestMainsParameters)
{
	const struct { std::vector<float> w; const char *text; } good[] =
	{
		{ { 1760, 230, 0.4, 1 }, "phase 1, switching period 67.1s" }, { { 1760, 230, 0.3 }, "phase 1, switching period 26.7s" },
		{ { 1760, 400, 0.48, 12 }, "phase 12, switching period 5.0s" }, { { 1760, 230, 0.4, 31 }, "phase 13, switching period 67.1s" },
		{ { 1760, 240, 0.4, 3 }, "phase 3, switching period 51.1s" },
	};
	for (const auto& g : good)
	{
		String<StringLength256> reply;
		LocalHeater h(0, W(g.w));
		CHECK(h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef()) == GCodeResult::ok, "%s", reply.c_str());
		h.ReportDetails(reply.GetRef());
		CHECK(strstr(reply.c_str(), g.text) != nullptr, "wanted %s: %s", g.text, reply.c_str());
	}
	const std::vector<float> bad[] = { { -1 }, { 1760, 120 }, { 1760, 500 }, { 1760, 230, 0 }, { 1760, 230, 3 }, { 1760, 230, 0.4, 0 }, { 1760, 230, 0.4, 4 },
										{ 1760, 230, 0.4, 11 }, { 1760, 230, 0.4, 20 }, { 1760, 230, 0.4, 1.5 }, { 1760, 230, 0.4, -1 }, { 1760, 230, 0.4, 42 }, { 1760, 230, 0.4, 1, 1 } };
	for (const auto& b : bad)
	{
		bool thrown = false;
		try { (void)W(b); } catch (const GCodeException&) { thrown = true; }
		CHECK(thrown, "accepted W%.1f... with %zu values", (double)b[0], b.size());
	}
	{ String<StringLength256> reply; LocalHeater h(0, W({ 2150 })); CHECK(h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef()) == GCodeResult::error, "2150W accepted"); }
}

// A heater with its own bed, for the tests with more than one
struct Load
{
	LocalHeater h;
	Bed bed;
	float reading = 20.0, lastOutput = 0.0, sumT = 0.0;
	uint32_t numT = 0;
	double edgeFlicker;																// flicker impression time per edge
	GCodeResult result;

	explicit Load(std::vector<float> w) : h(0, W(w)), edgeFlicker(2.3 * pow(W(w).voltageChange, 3.2))
	{
		String<StringLength256> reply;
		result = h.ConfigurePortAndSensor("out7", 250, 0, -1, reply.GetRef());
		h.SetAsBedHeater();
		GCodeBuffer gb; gb.params = {{'R', 0.25}, {'K', 0.1}, {'D', 3.0}, {'E', 1.35}, {'S', 1.0}, {'B', 0}};
		h.SetOrReportModel(0, gb, reply.GetRef());
	}
	bool Tick()																		// returns true if the output changed
	{
		sensorTemperature = reading;
		h.Spin();
		const float out = PwmPort::portValue;										// Spin has written it
		bed.Step(out);
		reading = sensorTemperature; sumT += reading; ++numT;
		const bool changed = out != lastOutput;
		lastOutput = out;
		return changed;
	}
	std::string Details() { String<StringLength256> reply; h.ReportDetails(reply.GetRef()); return reply.c_str(); }
};

// Hold with these heaters, all on one phase. Returns the highest Pst in any 600 seconds.
static double RunPhase(const char *name, std::vector<Load*> loads, float target)
{
	now += 10000000;
	String<StringLength256> reply;
	for (Load *l : loads) { l->Tick(); l->h.SetTemperature(target, true); l->h.SetActiveOrStandby(true, reply.GetRef()); }
	std::deque<std::pair<uint32_t, double>> edges;
	double worst = 0.0; uint32_t minDistance = 1000000, lastEdge = 0;
	const uint32_t start = now;
	while (now - start < 9000000)
	{
		now += 250;
		if (now - start == 1800000) { for (Load *l : loads) { l->sumT = 0.0; l->numT = 0; } }
		for (Load *l : loads)
		{
			if (l->Tick())
			{
				if (now - start > 1800000) { minDistance = std::min(minDistance, now - lastEdge); }
				lastEdge = now;
				edges.push_back({ now, l->edgeFlicker });
				while (now - edges.front().first >= 600000) { edges.pop_front(); }
				double sum = 0.0;
				for (const auto& e : edges) { sum += e.second; }
				worst = std::max(worst, pow(sum/600.0, 1/3.2));
			}
		}
	}
	printf("  %-34s worst Pst %.3f, edges at least %ums apart, mean", name, worst, minDistance);
	for (Load *l : loads) { const float e = l->sumT/l->numT - target; printf(" %+.2f", (double)e); CHECK(fabsf(e) <= 0.5, "mean"); }
	printf("\n");
	CHECK(worst <= 0.61, "Pst %.3f", worst);
	CHECK(loads.size() == 1 || minDistance >= 1000, "edges %u ms apart", minDistance);
	CHECK(faultText.empty(), "%s", faultText.c_str());
	return worst;
}

TEST(TestPhases)
{
	faultText.clear(); sensorFails = false;
	{	// The same two beds on one phase: without staggering they would switch together
		Load a({ 880, 230, 0.4, 2 });
		CHECK(a.Details().find("period 7.3s") != std::string::npos, "%s", a.Details().c_str());
		{
			Load b({ 880, 230, 0.4, 2 });
			CHECK(a.Details().find("period 14.6s") != std::string::npos && b.Details().find("period 14.6s") != std::string::npos, "%s", a.Details().c_str());
			RunPhase("2 x 880W", { &a, &b }, 85.0);
		}
		CHECK(a.Details().find("period 7.3s") != std::string::npos, "after deleting the other: %s", a.Details().c_str());
		Load c({ 1760, 230, 0.4, 1 });
		CHECK(a.Details().find("period 7.3s") != std::string::npos && c.Details().find("period 67.1s") != std::string::npos, "other phase: %s", a.Details().c_str());
	}
	{ Load a({ 1760 }), b({ 500 }); RunPhase("1760W + 500W", { &a, &b }, 85.0); }
	{ Load a({ 880 }), b({ 880 }), c({ 880 }); RunPhase("3 x 880W", { &a, &b, &c }, 60.0); }
	{	// A heater between two phases loads both
		Load a({ 880, 230, 0.4, 1 }), b({ 880, 230, 0.4, 2 }), c({ 3600, 400, 0.48, 12 });
		CHECK(a.Details().find("phase 1, switching period 41.7s") != std::string::npos && b.Details().find("phase 2, switching period 41.7s") != std::string::npos
				&& c.Details().find("phase 12, switching period 41.7s") != std::string::npos, "%s %s %s", a.Details().c_str(), b.Details().c_str(), c.Details().c_str());
	}
	{	// Too much for one phase: the second is refused, the first keeps working alone when it has gone
		Load a({ 1760 });
		{ Load b({ 1760 }); CHECK(b.result == GCodeResult::error, "accepted"); }
		{ Load b({ 1760, 230, 0.4, 2 }); CHECK(b.result == GCodeResult::ok, "other phase refused"); }
		CHECK(a.Details().find("period 67.1s") != std::string::npos, "%s", a.Details().c_str());
	}
}

TEST(TestWaiting)
{
	// M116: the mean fits although the reading is out of tolerance during the ripple
	Rig r; r.Set(110.0); r.Run(3600);
	unsigned int readingOut = 0, meanOut = 0;
	for (int i = 0; i < 4 * 670; ++i)
	{
		r.Tick();
		readingOut += fabsf(heater->GetTemperature() - 110.0) > TemperatureCloseEnough;
		meanOut += fabsf(heater->GetMeanTemperature() - 110.0) > TemperatureCloseEnough;
	}
	printf("  out of tolerance: reading %u, mean %u of 2680 samples\n", readingOut, meanOut);
	CHECK(readingOut != 0 && meanOut == 0, "mean");
}

int main(int argc, char **argv)
{
	const struct { const char *name; void (*f)(); } tests[] =
	{
		{ "Hold", TestHold }, { "WrongModel", TestWrongModel }, { "OtherPeriods", TestOtherPeriods }, { "FanDisturbance", TestFanDisturbance },
		{ "SetpointChanges", TestSetpointChanges }, { "Suspend", TestSuspend }, { "SwitchOffIsImmediate", TestSwitchOffIsImmediate },
		{ "MonitorLimit", TestMonitorLimit }, { "FaultDetection", TestFaultDetection }, { "Tuning", TestTuning }, { "Replies", TestReplies },
		{ "Power", TestPower }, { "MainsParameters", TestMainsParameters }, { "Phases", TestPhases }, { "Waiting", TestWaiting },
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
