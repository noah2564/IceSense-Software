#include "statusled.h"

#include <cmath>
#include <cstring>

namespace statusled {

const char* mainName(Main m) {
  switch (m) {
    case Main::Starting: return "starting";
    case Main::NoBaseline: return "no_baseline";
    case Main::CapFault: return "cap_fault";
    case Main::Clear: return "clear";
    case Main::Condensation: return "condensation";
    case Main::Melting: return "melting";
    case Main::Frost: return "frost";
    case Main::Ice: return "ice";
    case Main::Defrost: return "defrost";
  }
  return "starting";
}

static const char* const HEALTH_NAMES[HEALTH_CODES] = {"cap", "web", "net", "sensor", "attention"};
static const uint8_t HEALTH_TICKS[HEALTH_CODES] = {1, 2, 1, 2, 3};
static const bool HEALTH_RED[HEALTH_CODES] = {true, true, false, false, false};

const char* healthName(int bit) { return bit >= 0 && bit < HEALTH_CODES ? HEALTH_NAMES[bit] : ""; }
static int bitIndex(uint8_t code) {
  for (int i = 0; i < HEALTH_CODES; i++)
    if (code == (1u << i)) return i;
  return -1;
}
int ticks(uint8_t code) { const int i = bitIndex(code); return i < 0 ? 1 : HEALTH_TICKS[i]; }
static Rgb tickColour(uint8_t code) { const int i = bitIndex(code); return i < 0 ? GREEN : HEALTH_RED[i] ? RED : YELLOW; }

const char* modeName(Mode m) { return m == Mode::AutoOff ? "auto" : m == Mode::Off ? "off" : "on"; }
bool parseMode(const char* s, Mode& m) {
  if (!s) return false;
  if (!strcmp(s, "on")) m = Mode::On;
  else if (!strcmp(s, "auto")) m = Mode::AutoOff;
  else if (!strcmp(s, "off")) m = Mode::Off;
  else return false;
  return true;
}
const char* specialName(Special s) {
  switch (s) {
    case Special::LampTest: return "lamp_test";
    case Special::Restart: return "restart";
    case Special::Identify: return "identify";
    case Special::None: break;
  }
  return nullptr;
}

static Rgb scale(Rgb c, float f, uint8_t level) {
  const float k = f * level / 255.0f;
  return {(uint8_t)lroundf(c.r * k), (uint8_t)lroundf(c.g * k), (uint8_t)lroundf(c.b * k)};
}
Rgb booting(uint8_t level) { return scale(WHITE, 0.35f, level); }

// Main colour and its pattern: 's' steady, 'b' breathing, 'l' slow blink, 'f' fast blink.
static void mainLook(Main m, Rgb& c, char& p) {
  switch (m) {
    case Main::Starting: c = WHITE; p = 'b'; return;
    case Main::NoBaseline: c = YELLOW; p = 'l'; return;
    case Main::CapFault: c = RED; p = 'f'; return;
    case Main::Clear: c = GREEN; p = 's'; return;
    case Main::Condensation: c = CYAN; p = 's'; return;
    case Main::Melting: c = CYAN; p = 'b'; return;
    case Main::Frost: c = BLUE; p = 's'; return;
    case Main::Ice: c = PURPLE; p = 's'; return;
    case Main::Defrost: c = ORANGE; p = 's'; return;
  }
  c = WHITE; p = 'b';
}
static float pattern(char p, uint32_t x) {   // x = ms into the main part of the cycle
  switch (p) {
    case 'b': { const float s = sinf(3.14159265f * (float)x / MAIN_MS); return 0.08f + 0.92f * s * s; }
    case 'l': return x % SLOW_BLINK_MS < SLOW_BLINK_MS / 2 ? 1.0f : 0.0f;
    case 'f': return x % FAST_BLINK_MS < FAST_BLINK_MS / 2 ? 1.0f : 0.0f;
    default: return 1.0f;
  }
}
static Rgb wheel(uint32_t x) {   // x in [0, RAINBOW_MS): fully saturated hue
  const uint32_t p = x * 1536u / RAINBOW_MS;
  const uint8_t v = (uint8_t)(p & 255u), w = (uint8_t)(255u - v);
  switch (p >> 8) {
    case 0: return {255, v, 0};
    case 1: return {w, 255, 0};
    case 2: return {0, 255, v};
    case 3: return {0, w, 255};
    case 4: return {v, 0, 255};
    default: return {255, 0, w};
  }
}

void StatusLed::begin(uint32_t now) {
  started_ = true; lampDone_ = false; bootWindow_ = true;
  bootMs_ = now; cycleLen_ = 0;
}

void StatusLed::identify(uint32_t now) {
  identifying_ = true; identifyMs_ = now;
  woken_ = true; wakeUntil_ = now + t_.identifyMs + t_.awakeMs;
}

bool StatusLed::awake(const Inputs& in, uint32_t now) {
  if (in.mode == Mode::On) return true;
  if (bootWindow_ && now - bootMs_ < (in.mode == Mode::Off ? t_.bootShowMs : t_.awakeMs)) return true;
  if (woken_) {
    if ((int32_t)(now - wakeUntil_) < 0) return true;
    woken_ = false;
  }
  // Auto-off lights up again by itself for problems someone has to fix.
  return in.mode == Mode::AutoOff &&
         (in.main == Main::CapFault || in.main == Main::NoBaseline || (in.health & (H_CAP | H_WEB)));
}

void StatusLed::nextCycle(const Inputs& in, uint32_t now) {
  // Keep the rhythm when only a little late (loop() was busy), else start the new cycle now.
  cycleMs_ = cycleLen_ && now - cycleMs_ < 2 * cycleLen_ ? cycleMs_ + cycleLen_ : now;
  code_ = 0;
  for (int i = 1; i <= HEALTH_CODES; i++) {   // the next active code after the one shown last
    const int b = (lastIdx_ + i + HEALTH_CODES) % HEALTH_CODES;
    if (in.health & (1u << b)) { code_ = (uint8_t)(1u << b); lastIdx_ = b; break; }
  }
  if (!code_) lastIdx_ = -1;
  cycleLen_ = MAIN_MS + GAP_MS + (uint32_t)ticks(code_) * (TICK_ON_MS + TICK_OFF_MS) + END_MS;
}

Rgb StatusLed::frame(const Inputs& in, uint32_t now) {
  special_ = Special::None;
  lit_ = true;
  if (!started_) return booting(in.level);
  const uint32_t sinceBoot = now - bootMs_;
  if (bootWindow_ && sinceBoot >= (t_.awakeMs > t_.bootShowMs ? t_.awakeMs : t_.bootShowMs)) bootWindow_ = false;
  if (!lampDone_) {
    if (sinceBoot < 3 * LAMP_STEP_MS) {
      special_ = Special::LampTest;
      return scale(sinceBoot < LAMP_STEP_MS ? RED : sinceBoot < 2 * LAMP_STEP_MS ? GREEN : BLUE, 1.0f, in.level);
    }
    lampDone_ = true;
  }
  if (in.restarting) {
    special_ = Special::Restart; cycleLen_ = 0;
    return scale(WHITE, now % FAST_BLINK_MS < FAST_BLINK_MS / 2 ? 1.0f : 0.0f, in.level);
  }
  if (identifying_) {
    const uint32_t x = now - identifyMs_;
    if (x < t_.identifyMs) { special_ = Special::Identify; cycleLen_ = 0; return scale(wheel(x % RAINBOW_MS), 1.0f, in.level); }
    identifying_ = false;
  }
  if (!awake(in, now)) { lit_ = false; cycleLen_ = 0; return {}; }

  if (!cycleLen_ || now - cycleMs_ >= cycleLen_) nextCycle(in, now);
  const uint32_t x = now - cycleMs_;
  if (x < MAIN_MS) {
    Rgb c; char p;
    mainLook(in.main, c, p);
    return scale(c, pattern(p, x), in.level);
  }
  const uint32_t t = x - MAIN_MS;
  if (t < GAP_MS) return {};
  const uint32_t step = TICK_ON_MS + TICK_OFF_MS, k = (t - GAP_MS) / step, r = (t - GAP_MS) % step;
  if (k < (uint32_t)ticks(code_) && r < TICK_ON_MS) return scale(tickColour(code_), 1.0f, in.level);
  return {};
}

}  // namespace statusled
