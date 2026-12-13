// Onboard RGB status LED (WS2812-type on the ESP32-S3-DevKitC-1): what it shows, as a function of the device
// state and the time. No Arduino dependencies, so it is tested on the PC (tests/test_statusled.py, host check).
//
// One cycle (about 4 s): the main colour for MAIN_MS (the ice state, or why there is none), a short dark gap, then
// 1-3 short ticks: green = all fine, yellow = a warning, red = a fault. Several active codes take turns, one per
// cycle, in the order of the H_* bits (red first). Special sequences replace the cycle: lamp test after boot
// (red, green, blue), restart (white, fast blink), identify (rainbow).
// The README "Status LED" table and the page legend (web/index.html) describe the same signals: keep them in step.
#pragma once
#include <cstdint>

namespace statusled {

// Main colour. The names are reported in /api/state (led.main).
enum class Main : uint8_t { Starting, NoBaseline, CapFault, Clear, Condensation, Melting, Frost, Ice, Defrost };
const char* mainName(Main m);   // "starting", "no_baseline", "cap_fault", "clear", ..., "defrost"

// Health codes (bit mask). Bit order = turn order and must stay: red codes first, then by tick count.
enum : uint8_t {
  H_CAP = 1 << 0,        // 1 red: no capacitive samples (goes with Main::CapFault)
  H_WEB = 1 << 1,        // 2 red: web page files missing (uploadfs not run, or the web filesystem failed)
  H_NET = 1 << 2,        // 1 yellow: saved WiFi not joined, or MQTT broker unreachable (after a grace time)
  H_SENSOR = 1 << 3,     // 2 yellow: some sensor reads failing (resistive, a temperature chip, some capacitive)
  H_ATTENTION = 1 << 4,  // 3 yellow: output test, data log not writable, windows dropped, SKIP_LOGIN build
};
constexpr int HEALTH_CODES = 5;
const char* healthName(int bit);   // bit index 0..4 -> "cap", "web", "net", "sensor", "attention"
int ticks(uint8_t code);           // ticks shown for one H_* code (0 = all fine: 1 green tick)

enum class Mode : uint8_t { On = 0, AutoOff = 1, Off = 2 };   // NVS led_mode stores these numbers
const char* modeName(Mode m);      // "on", "auto", "off"
bool parseMode(const char* s, Mode& m);

enum class Special : uint8_t { None, LampTest, Restart, Identify };
const char* specialName(Special s);   // nullptr for None

struct Rgb {   // no default member values: the ESP32 toolchain is C++11, where they stop {r, g, b} initialisation
  uint8_t r, g, b;
  bool operator==(const Rgb& o) const { return r == o.r && g == o.g && b == o.b; }
  bool operator!=(const Rgb& o) const { return !(*this == o); }
};

struct Inputs {
  Main main = Main::Starting;
  uint8_t health = 0;          // H_* bits that are active now
  bool restarting = false;     // a restart is scheduled
  Mode mode = Mode::On;
  uint8_t level = 24;          // brightness: value of a full channel (1..255)
};

struct Timing {
  uint32_t awakeMs;      // Auto-off: lit this long after boot; Auto-off and Off: this long after Identify
  uint32_t bootShowMs;   // Off: lit this long after boot
  uint32_t identifyMs;   // Identify: rainbow this long
};

// Pattern timing in ms. Part of the documented signal language: change the README and the page legend too.
constexpr uint32_t MAIN_MS = 3000, GAP_MS = 250, TICK_ON_MS = 150, TICK_OFF_MS = 220, END_MS = 150;
constexpr uint32_t LAMP_STEP_MS = 250;                 // lamp test: red, green, blue
constexpr uint32_t SLOW_BLINK_MS = 1000, FAST_BLINK_MS = 250, RAINBOW_MS = 3000;

// Colour at full scale. Tune by eye on the board: a WS2812 mixes differently from a screen.
constexpr Rgb WHITE{255, 255, 255}, RED{255, 0, 0}, GREEN{0, 255, 0}, BLUE{0, 0, 255}, YELLOW{255, 150, 0},
    ORANGE{255, 45, 0}, CYAN{0, 255, 190}, PURPLE{150, 0, 255};

// What setup() shows before the LED logic runs (dim white: the firmware is starting).
Rgb booting(uint8_t level);

class StatusLed {
 public:
  explicit StatusLed(const Timing& t) : t_(t) {}
  void begin(uint32_t now);                     // end of setup(): lamp test, then the cycle
  void identify(uint32_t now);                  // rainbow, then lit for awakeMs (Auto-off and Off)
  Rgb frame(const Inputs& in, uint32_t now);    // colour to show now (brightness applied); advances the cycle
  // What the last frame() showed (for /api/state).
  bool lit() const { return lit_; }             // false = dark because of the mode
  Special special() const { return special_; }
  uint8_t code() const { return code_; }        // H_* code of the current cycle's ticks, 0 = all fine

 private:
  bool awake(const Inputs& in, uint32_t now);
  void nextCycle(const Inputs& in, uint32_t now);
  Timing t_;
  bool started_ = false, lampDone_ = false, bootWindow_ = true, identifying_ = false, woken_ = false;
  uint32_t bootMs_ = 0, identifyMs_ = 0, wakeUntil_ = 0;
  uint32_t cycleMs_ = 0, cycleLen_ = 0;          // cycleLen_ 0 = start a new cycle at the next lit frame
  int lastIdx_ = -1;                             // bit index of the code shown last (turns)
  uint8_t code_ = 0;
  bool lit_ = false;
  Special special_ = Special::None;
};

}  // namespace statusled
