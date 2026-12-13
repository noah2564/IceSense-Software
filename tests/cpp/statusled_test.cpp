// Unit test for firmware/lib/statusled (run by tests/test_statusled.py). Prints "<n> failures".
#include <cstdio>
#include <cstring>

#include "statusled.h"

using namespace statusled;

static int failures = 0;
#define CHECK(cond, what)                                              \
  do {                                                                 \
    if (!(cond)) { failures++; printf("FAIL %s (line %d)\n", what, __LINE__); } \
  } while (0)

static const Timing T{600000, 15000, 10000};
static const uint32_t BOOT = 1000, START = BOOT + 3 * LAMP_STEP_MS;   // first cycle starts after the lamp test
static const uint32_t STEP = TICK_ON_MS + TICK_OFF_MS;
static const uint8_t LED_TEST_LEVEL = 110;
static uint32_t cycleLen(int ticks) { return MAIN_MS + GAP_MS + ticks * STEP + END_MS; }
static Rgb lvl(Rgb c, uint8_t level) {   // full-scale colour at a brightness level, rounded like the library
  auto ch = [level](uint8_t v) { return (uint8_t)((v * level + 127) / 255); };
  return {ch(c.r), ch(c.g), ch(c.b)};
}
static bool dark(Rgb c) { return !c.r && !c.g && !c.b; }
static Inputs in(Main m, uint8_t health = 0, Mode mode = Mode::On) {
  Inputs i; i.main = m; i.health = health; i.mode = mode; i.level = 255; return i;
}
// The tick code shown in the cycle that starts at `t0` (frames at its start, then in its tick part).
static uint8_t codeOf(StatusLed& l, const Inputs& i, uint32_t t0) { l.frame(i, t0); return l.code(); }

int main() {
  {  // before begin(): dim white; lamp test red, green, blue; then the main colour
    StatusLed l(T);
    Inputs i = in(Main::Frost);
    CHECK(l.frame(i, 0) == booting(255) && booting(255).r > 0 && booting(255).r < 255, "dim white before begin()");
    l.begin(BOOT);
    CHECK(l.frame(i, BOOT + 10) == RED && l.special() == Special::LampTest, "lamp test red");
    CHECK(l.frame(i, BOOT + LAMP_STEP_MS + 10) == GREEN, "lamp test green");
    CHECK(l.frame(i, BOOT + 2 * LAMP_STEP_MS + 10) == BLUE, "lamp test blue");
    l.frame(i, START);   // the first cycle starts with the first frame after the lamp test
    CHECK(l.frame(i, START + 100) == BLUE && l.special() == Special::None, "frost: steady blue after the lamp test");
    CHECK(l.frame(i, START + 2900) == BLUE, "frost steady for the whole main part");
    CHECK(dark(l.frame(i, START + MAIN_MS + 100)), "gap after the main part is dark");
    CHECK(l.frame(i, START + MAIN_MS + GAP_MS + 50) == GREEN, "all fine: one green tick");
    CHECK(dark(l.frame(i, START + MAIN_MS + GAP_MS + TICK_ON_MS + 50)), "dark after the tick");
    CHECK(dark(l.frame(i, START + MAIN_MS + GAP_MS + STEP + 50)), "only one tick when all is fine");
    CHECK(l.frame(i, START + cycleLen(1) + 10) == BLUE, "next cycle starts with the main colour");
  }
  {  // colours of the steady states, defrost, brightness
    const Main ms[] = {Main::Clear, Main::Condensation, Main::Ice, Main::Defrost};
    const Rgb cs[] = {GREEN, CYAN, PURPLE, ORANGE};
    for (int k = 0; k < 4; k++) {
      StatusLed l(T); l.begin(BOOT);
      CHECK(l.frame(in(ms[k]), START + 500) == cs[k], mainName(ms[k]));
    }
    StatusLed l(T); l.begin(BOOT);
    Inputs i = in(Main::Frost); i.level = LED_TEST_LEVEL;
    CHECK(l.frame(i, START + 500) == lvl(BLUE, LED_TEST_LEVEL), "brightness scales the colour");
  }
  {  // blink and breathing patterns
    StatusLed a(T); a.begin(BOOT);
    CHECK(a.frame(in(Main::NoBaseline), START + 100) == YELLOW, "no baseline: yellow on");
    CHECK(dark(a.frame(in(Main::NoBaseline), START + 600)), "no baseline: off in the second half of each second");
    CHECK(a.frame(in(Main::NoBaseline), START + 1100) == YELLOW, "no baseline: on again");
    StatusLed b(T); b.begin(BOOT);
    CHECK(b.frame(in(Main::CapFault, H_CAP), START + 50) == RED, "cap fault: red on");
    CHECK(dark(b.frame(in(Main::CapFault, H_CAP), START + 200)), "cap fault: fast blink off");
    CHECK(b.frame(in(Main::CapFault, H_CAP), START + 300) == RED, "cap fault: 4 blinks per second");
    StatusLed c(T); c.begin(BOOT);
    const Rgb dim = c.frame(in(Main::Starting), START + 10), full = c.frame(in(Main::Starting), START + MAIN_MS / 2);
    CHECK(dim.r > 0 && dim.r < 40 && full == WHITE && dim.r == dim.g && dim.g == dim.b, "starting: white breathing");
    StatusLed d(T); d.begin(BOOT);
    const Rgb m1 = d.frame(in(Main::Melting), START + 10), m2 = d.frame(in(Main::Melting), START + MAIN_MS / 2);
    CHECK(m2 == CYAN && m1.g < m2.g && m1.g > 0, "melting: cyan breathing");
  }
  {  // health ticks: counts and colours; several codes take turns, red first
    StatusLed l(T); l.begin(BOOT);
    Inputs i = in(Main::Frost, H_NET | H_ATTENTION | H_WEB);
    uint32_t t = START;
    CHECK(codeOf(l, i, t) == H_WEB, "first turn: the red code");
    const uint32_t tick0 = t + MAIN_MS + GAP_MS + 50;
    CHECK(l.frame(i, tick0) == RED && dark(l.frame(i, tick0 + TICK_ON_MS)) && l.frame(i, tick0 + STEP) == RED &&
          dark(l.frame(i, tick0 + 2 * STEP)), "web page missing: 2 red ticks");
    t += cycleLen(2);
    CHECK(codeOf(l, i, t) == H_NET, "second turn: network");
    CHECK(l.frame(i, t + MAIN_MS + GAP_MS + 50) == YELLOW && dark(l.frame(i, t + MAIN_MS + GAP_MS + STEP + 50)),
          "network: 1 yellow tick");
    t += cycleLen(1);
    CHECK(codeOf(l, i, t) == H_ATTENTION, "third turn: attention");
    const uint32_t a0 = t + MAIN_MS + GAP_MS + 50;
    CHECK(l.frame(i, a0 + 2 * STEP) == YELLOW && dark(l.frame(i, a0 + 3 * STEP)), "attention: 3 yellow ticks");
    t += cycleLen(3);
    CHECK(codeOf(l, i, t) == H_WEB, "turns start over with the red code");
    CHECK(ticks(H_CAP) == 1 && ticks(H_SENSOR) == 2 && ticks(0) == 1, "tick counts");
  }
  {  // loop() blocked for longer than two cycles: the next cycle starts at once, from its beginning
    StatusLed l(T); l.begin(BOOT);
    l.frame(in(Main::Clear), START);
    CHECK(l.frame(in(Main::Clear), START + 5 * cycleLen(1) + 100) == GREEN, "late frame starts a new cycle");
  }
  {  // mode Off: lamp test and status for bootShowMs, then dark; Identify: rainbow, then status for awakeMs
    StatusLed l(T); l.begin(BOOT);
    Inputs i = in(Main::Frost, 0, Mode::Off);
    CHECK(l.frame(i, BOOT + 10) == RED, "Off: lamp test still shown");
    CHECK(l.frame(i, START + 500) == BLUE && l.lit(), "Off: status shown right after boot");
    CHECK(dark(l.frame(i, BOOT + T.bootShowMs + 100)) && !l.lit(), "Off: dark after the boot window");
    Inputs f = in(Main::CapFault, H_CAP, Mode::Off);
    CHECK(dark(l.frame(f, BOOT + T.bootShowMs + 200)), "Off: stays dark even for a fault");
    const uint32_t id = BOOT + 60000;
    l.identify(id);
    const Rgb r1 = l.frame(i, id + 100), r2 = l.frame(i, id + 1100);
    CHECK(l.special() == Special::Identify && l.lit() && r1 != r2 && !(r1.r == r1.g && r1.g == r1.b), "Identify: rainbow");
    l.frame(i, id + T.identifyMs + 10);
    CHECK(l.lit() && l.special() == Special::None, "after Identify: status again, also in Off");
    CHECK(dark(l.frame(i, id + T.identifyMs + T.awakeMs + 100)), "Off: dark again after the awake time");
  }
  {  // mode Auto-off: lit for awakeMs after boot, then dark unless there is a problem someone must fix
    StatusLed l(T); l.begin(BOOT);
    const uint32_t late = BOOT + T.awakeMs + 1000;
    CHECK(!dark(l.frame(in(Main::Clear, 0, Mode::AutoOff), BOOT + T.awakeMs - 5000)) && l.lit(), "Auto-off: lit during the first minutes");
    CHECK(dark(l.frame(in(Main::Clear, 0, Mode::AutoOff), late)) && !l.lit(), "Auto-off: dark afterwards");
    CHECK(dark(l.frame(in(Main::Frost, H_NET | H_SENSOR | H_ATTENTION, Mode::AutoOff), late + 100)), "Auto-off: yellow codes stay dark");
    l.frame(in(Main::NoBaseline, 0, Mode::AutoOff), late + 200);
    CHECK(l.lit(), "Auto-off: lights again without a baseline");
    l.frame(in(Main::Clear, H_WEB, Mode::AutoOff), late + 300);
    CHECK(l.lit(), "Auto-off: lights again for a red code");
    l.frame(in(Main::CapFault, H_CAP, Mode::AutoOff), late + 400);
    CHECK(l.lit(), "Auto-off: lights again for a capacitive fault");
    CHECK(dark(l.frame(in(Main::Clear, 0, Mode::AutoOff), late + 500)), "Auto-off: dark again once fixed");
  }
  {  // a scheduled restart: white fast blink, in every mode
    StatusLed l(T); l.begin(BOOT);
    Inputs i = in(Main::Clear, 0, Mode::Off); i.restarting = true;
    const uint32_t t = BOOT + 100000;
    const Rgb on = l.frame(i, t - t % FAST_BLINK_MS + 10), off = l.frame(i, t - t % FAST_BLINK_MS + 200);
    CHECK(on == WHITE && dark(off) && l.special() == Special::Restart, "restart: white fast blink, even in Off");
  }
  {  // names used by the API
    Mode m;
    CHECK(parseMode("auto", m) && m == Mode::AutoOff && parseMode("off", m) && m == Mode::Off && !parseMode("dim", m) &&
          !parseMode(nullptr, m), "parseMode");
    CHECK(!strcmp(modeName(Mode::AutoOff), "auto") && !strcmp(mainName(Main::NoBaseline), "no_baseline") &&
          !strcmp(healthName(4), "attention") && !specialName(Special::None) &&
          !strcmp(specialName(Special::Identify), "identify"), "names");
  }
  printf("%d failures\n", failures);
  return failures ? 1 : 0;
}
