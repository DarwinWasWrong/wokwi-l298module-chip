// L298N dual H-bridge - Wokwi custom chip
//
// Pins (must match moduleLN298.chip.json):
//   ENA IN1 IN2 M1 M2  ENA_5V   (channel A)
//   ENB IN3 IN4 M3 M4  ENB_5V   (channel B)
//   VCC GND MOTOR_V
//
// Behaviour (matches the real module):
//   EN low / 0 % duty      -> both outputs 0 V
//   IN1=H IN2=L            -> M1 = V * duty, M2 = 0   (forward)
//   IN1=L IN2=H            -> M1 = 0, M2 = V * duty   (reverse)
//   IN1 == IN2, EN on      -> BRAKE: both outputs = V (motor terminals shorted)
//                             (shown as a full red bar on the motor chip)
//
// ENA can be: jumpered to ENA_5V, held HIGH/LOW with digitalWrite,
// or driven with PWM (analogWrite / ledc). A steady level is detected by
// a watchdog timer (no edges for PWM_TIMEOUT_NS) and treated as 100 % / 0 %.
//
// Display: the chip draws an L298N board picture (needs "display" in
// moduleLN298.chip.json, 100 x 70). Live indicators:
//   - header pins ENA IN1 IN2 IN3 IN4 ENB light green when high
//   - per channel: LED + level bar (green fwd, yellow rev, red brake)
//
// Controls "jumperENA" / "jumperENB" (0 or 1, default 0) fit the enable
// jumper: 1 = EN tied to 5 V on the board (always enabled, full speed, the
// Arduino's EN pin is ignored); 0 = jumper removed, EN follows the Arduino.
// On the board picture each jumper sits where it does on the real module,
// on the end of the ENA..ENB header: a black cap over EN + 5V when fitted,
// two bare pins when removed.
//
// Attribute "supplyVoltage" (default 12 V) is the motor supply.
// Attribute "voltageDrop"   (default 2 V) is the loss across the bridge.
// Output at 100 % duty = supplyVoltage - voltageDrop (never below 0).
// Set them in diagram.json  "attrs": { "supplyVoltage": "9", "voltageDrop": "2" }
// or with the sliders defined in moduleLN298.chip.json "controls".
//
// Changes (2026-12):
//   - pin names now match moduleLN298.chip.json (ENA_5V, ENB_5V, VCC, GND, MOTOR_V)
//   - a new drive direction is only entered while EN is actually high, like
//     brake already was. Fixes a full-power reverse glitch on brake -> coast:
//     EN went low, then IN1 went low a moment before IN2, and the old 100 %
//     duty (kept until the 50 ms watchdog) drove the motor in reverse.

#include "wokwi-api.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>

#define DEFAULT_SUPPLY_V 12.0f        // motor supply voltage
#define DEFAULT_DROP_V    2.0f        // typical L298N bridge loss
#define WATCHDOG_US     10000         // watchdog period: 10 ms
#define PWM_TIMEOUT_NS  50000000ULL   // no EN edge for 50 ms => steady level

typedef struct rgba { uint8_t r, g, b, a; } rgba_t;

struct chip_state;

typedef struct {
  struct chip_state *chip;   // owner, for drawing
  uint8_t side;              // 0 = channel A (left), 1 = channel B (right)
  const char *name;
  pin_t en, in_a, in_b, out_a, out_b;

  bool     have_rise, have_fall;
  uint64_t last_rise, last_fall, last_edge;
  uint64_t high_ns, low_ns;

  uint32_t supply_attr;  // "supplyVoltage" attribute handle
  uint32_t drop_attr;    // "voltageDrop" attribute handle
  uint32_t jumper_attr;  // "jumperENA" / "jumperENB": 1 = jumper fitted
  bool     jumper_was;   // jumper state seen at the last watchdog tick

  int   duty;       // 0..100 %
  int   last_duty;  // last value written to the outputs
  float last_v;     // last supply voltage used
  int last_dir;   // 1 fwd, -1 rev, 0 stop, 2 brake, -2 = nothing written yet
} channel_t;

typedef struct chip_state {
  channel_t a, b;
  buffer_t framebuffer;
  uint32_t fb_w, fb_h;
  int8_t   pin_lit[6];       // cached header pin state, -1 = not drawn
  pin_t ena_5v, enb_5v;
  pin_t vcc, gnd, motor_v;
  timer_t watchdog;
} chip_state_t;

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static const rgba_t C_PCB      = { 0xB8, 0x14, 0x14, 0xFF };
static const rgba_t C_PCB_EDGE = { 0x70, 0x08, 0x08, 0xFF };
static const rgba_t C_BLACK    = { 0x10, 0x10, 0x10, 0xFF };
static const rgba_t C_FIN      = { 0x48, 0x48, 0x48, 0xFF };
static const rgba_t C_BLUE     = { 0x18, 0x5C, 0xD8, 0xFF };
static const rgba_t C_SCREW    = { 0xB4, 0xB4, 0xB4, 0xFF };
static const rgba_t C_SLOT     = { 0x50, 0x50, 0x50, 0xFF };
static const rgba_t C_WHITE    = { 0xF0, 0xF0, 0xF0, 0xFF };
static const rgba_t C_PIN_OFF  = { 0xC8, 0xA0, 0x30, 0xFF };
static const rgba_t C_PIN_ON   = { 0x40, 0xFF, 0x40, 0xFF };
static const rgba_t C_LED_OFF  = { 0x40, 0x40, 0x40, 0xFF };
static const rgba_t C_BAR_BG   = { 0x28, 0x28, 0x28, 0xFF };
static const rgba_t C_FWD      = { 0x30, 0xE8, 0x30, 0xFF };
static const rgba_t C_REV      = { 0xFF, 0xC8, 0x00, 0xFF };
static const rgba_t C_BRAKE    = { 0xFF, 0x20, 0x20, 0xFF };
static const rgba_t C_PWR_LED  = { 0xFF, 0x50, 0x50, 0xFF };
static const rgba_t C_CAP      = { 0x2C, 0x2C, 0x2C, 0xFF };   // black jumper cap
static const rgba_t C_CAP_HI   = { 0x90, 0x90, 0x90, 0xFF };   // cap highlight

#define BAR_TOP 19
#define BAR_H   20

static void px(struct chip_state *c, int x, int y, rgba_t col) {
  if (x < 0 || y < 0 || (uint32_t)x >= c->fb_w || (uint32_t)y >= c->fb_h) return;
  buffer_write(c->framebuffer, ((uint32_t)y * c->fb_w + (uint32_t)x) * 4, &col, 4);
}

static void rect(struct chip_state *c, int x, int y, int w, int h, rgba_t col) {
  for (int j = y; j < y + h; j++)
    for (int i = x; i < x + w; i++) px(c, i, j, col);
}

// 3x5 glyphs, drawn at 2x
static void glyph(struct chip_state *c, int x, int y, const uint8_t rows[5], rgba_t col) {
  for (int r = 0; r < 5; r++)
    for (int b = 0; b < 3; b++)
      if (rows[r] & (4 >> b)) rect(c, x + b * 2, y + r * 2, 2, 2, col);
}
static const uint8_t GLYPH_A[5] = { 2, 5, 7, 5, 5 };
static const uint8_t GLYPH_B[5] = { 6, 5, 6, 5, 6 };

static void screw(struct chip_state *c, int x, int y, bool vertical_slot) {
  rect(c, x, y, 6, 6, C_SCREW);
  if (vertical_slot) rect(c, x + 2, y + 1, 2, 4, C_SLOT);
  else               rect(c, x + 1, y + 2, 4, 2, C_SLOT);
}

static void draw_board(struct chip_state *c) {
  int W = (int)c->fb_w, H = (int)c->fb_h;

  // PCB with darker edge
  rect(c, 0, 0, W, H, C_PCB_EDGE);
  rect(c, 1, 1, W - 2, H - 2, C_PCB);

  // mounting holes
  int hx[2] = { 2, W - 5 }, hy[2] = { 2, H - 5 };
  for (int i = 0; i < 2; i++)
    for (int j = 0; j < 2; j++) {
      rect(c, hx[i], hy[j], 3, 3, C_SCREW);
      px(c, hx[i] + 1, hy[j] + 1, C_BLACK);
    }

  // heatsink with fins
  rect(c, 28, 2, 44, 25, C_BLACK);
  for (int x = 29; x < 71; x += 4) rect(c, x, 4, 2, 21, C_FIN);
  rect(c, 28, 2, 44, 2, C_FIN);

  // output terminals: OUT1/OUT2 left, OUT3/OUT4 right
  rect(c, 2, 17, 11, 24, C_BLUE);
  screw(c, 4, 20, true);
  screw(c, 4, 32, true);
  rect(c, W - 13, 17, 11, 24, C_BLUE);
  screw(c, W - 11, 20, true);
  screw(c, W - 11, 32, true);

  // channel labels
  glyph(c, 5, 42, GLYPH_A, C_WHITE);
  glyph(c, W - 10, 42, GLYPH_B, C_WHITE);   // clear of the ENB jumper below

  // power terminal (12V GND 5V)
  rect(c, 33, 52, 30, 14, C_BLUE);
  for (int i = 0; i < 3; i++) screw(c, 35 + i * 9, 56, false);

  // 5 V regulator + power LED
  rect(c, 19, 50, 8, 6, C_BLACK);
  for (int i = 0; i < 3; i++) rect(c, 20 + i * 3, 56, 1, 3, C_SCREW);
  rect(c, 20, 61, 4, 4, C_BLACK);
  rect(c, 21, 62, 2, 2, C_PWR_LED);

  // control header ENA IN1 IN2 IN3 IN4 ENB (+ jumpers): drawn by draw_header
  for (int i = 0; i < 6; i++) c->pin_lit[i] = -1;

  // channel bar / LED surrounds
  for (int s = 0; s < 2; s++) {
    int x = s == 0 ? 14 : W - 20;
    rect(c, x, BAR_TOP - 1, 6, BAR_H + 2, C_BLACK);
    rect(c, x, BAR_TOP + BAR_H + 2, 6, 6, C_BLACK);
  }
}

// Channel indicator: dir 1 fwd, -1 rev, 2 brake, 0 stop; pct 0..100
static void draw_channel(channel_t *ch, int dir, int pct) {
  struct chip_state *c = ch->chip;
  int x = ch->side == 0 ? 15 : (int)c->fb_w - 19;
  rgba_t col = dir == 1 ? C_FWD : dir == -1 ? C_REV : dir == 2 ? C_BRAKE : C_LED_OFF;
  if (dir == 2) pct = 100;
  if (dir == 0) pct = 0;
  if (pct > 100) pct = 100;
  int fill = (pct * BAR_H + 50) / 100;

  for (int i = 0; i < BAR_H; i++)          // bar fills from the bottom
    rect(c, x, BAR_TOP + i, 4, 1, (BAR_H - i) <= fill ? col : C_BAR_BG);
  rect(c, x, BAR_TOP + BAR_H + 3, 4, 4, col);   // LED
}

// Control header, laid out like the real module:
//
//        5V              5V      <- second row only at the two ends
//        ENA IN1 IN2 IN3 IN4 ENB
//
// Each EN jumper bridges ENA (or ENB) to the 5V pin next to it.
//   fitted  -> black cap covering both pins (EN tied to 5 V)
//   removed -> two bare pins; the EN pin lights green when enabled
#define HDR_X 67   // left edge of the ENA pin
#define HDR_Y 58   // top of the ENA..ENB row; the 5V row is 5 px above

static void draw_pin(struct chip_state *c, int x, int y, rgba_t col) {
  rect(c, x, y, 5, 5, C_BLACK);          // plastic housing
  rect(c, x + 1, y + 1, 3, 3, col);      // pin
}

static void draw_header(struct chip_state *c) {
  bool lit[6] = {
    c->a.duty > 0, pin_read(c->a.in_a), pin_read(c->a.in_b),
    pin_read(c->b.in_a), pin_read(c->b.in_b), c->b.duty > 0,
  };
  for (int i = 0; i < 6; i++) {
    bool en_pin = (i == 0 || i == 5);
    bool fitted = en_pin && (i == 0 ? c->a : c->b).jumper_was;
    int8_t state = (int8_t)(lit[i] | (fitted << 1));
    if (c->pin_lit[i] == state) continue;

    int x = HDR_X + i * 5;
    if (en_pin) {
      rect(c, x, HDR_Y - 6, 5, 12, C_PCB);            // clear an old cap
      draw_pin(c, x, HDR_Y - 5, C_PIN_OFF);           // 5V pin
    }
    draw_pin(c, x, HDR_Y, lit[i] ? C_PIN_ON : C_PIN_OFF);
    if (fitted) {
      rect(c, x, HDR_Y - 6, 5, 12, C_CAP);            // jumper cap
      rect(c, x + 1, HDR_Y - 5, 3, 1, C_CAP_HI);      // highlight
    }
    c->pin_lit[i] = state;
  }
}

// ---------------------------------------------------------------------------

// Jumper fitted = EN tied to the board's 5 V: always enabled, Arduino EN pin ignored
static bool jumper_fitted(channel_t *ch) {
  return attr_read_float(ch->jumper_attr) > 0.5f;
}

static void update_outputs(channel_t *ch) {
  bool in_a = pin_read(ch->in_a);
  bool in_b = pin_read(ch->in_b);
  bool en_now = ch->jumper_was || pin_read(ch->en);

  // A new state (drive or brake) is entered only while EN is high right now,
  // then held through the low half of the PWM cycle. So when EN goes to 0
  // first and the IN pins change one at a time afterwards (coast after a
  // brake or a direction change), the passing IN1 != IN2 moment can never
  // drive the motor with the old duty.
  int dir = 0;
  if (ch->duty > 0) {
    int want = (in_a == in_b) ? 2 : (in_a ? 1 : -1);
    if (en_now || ch->last_dir == want) dir = want;
  }

  float drop   = attr_read_float(ch->drop_attr);
  if (drop < 0) drop = 0;
  float supply = attr_read_float(ch->supply_attr) - drop;   // usable voltage
  if (supply < 0) supply = 0;

  if (dir == ch->last_dir && ch->duty == ch->last_duty && supply == ch->last_v)
    return;  // nothing changed

  float v = supply * (float)ch->duty / 100.0f;
  if (dir == 2) {
    // brake: both terminals at the same (full) level
    pin_dac_write(ch->out_a, supply);
    pin_dac_write(ch->out_b, supply);
  } else {
    pin_dac_write(ch->out_a, dir ==  1 ? v : 0.0f);
    pin_dac_write(ch->out_b, dir == -1 ? v : 0.0f);
  }

  printf("L298N %s: %s %d%% (%.2f V)\n", ch->name,
         dir == 1 ? "forward" : dir == -1 ? "reverse" : dir == 2 ? "BRAKE" : "stop",
         ch->duty, dir == 2 ? supply : dir ? v : 0.0f);

  draw_channel(ch, dir, ch->duty);

  ch->last_dir  = dir;
  ch->last_duty = ch->duty;
  ch->last_v    = supply;
}

// EN pin edge: measure PWM high/low times
static void on_enable_change(void *user_data, pin_t pin, uint32_t value) {
  channel_t *ch = (channel_t *)user_data;
  uint64_t now = get_sim_nanos();

  if (ch->jumper_was) return;   // jumper fitted: the EN pin is not connected

  if (value) {
    if (ch->have_fall) ch->low_ns = now - ch->last_fall;
    ch->last_rise = now;
    ch->have_rise = true;
  } else {
    if (ch->have_rise) ch->high_ns = now - ch->last_rise;
    ch->last_fall = now;
    ch->have_fall = true;
  }
  ch->last_edge = now;

  // need one full high + low period before the duty is valid
  if (ch->high_ns && ch->low_ns) {
    uint64_t total = ch->high_ns + ch->low_ns;
    ch->duty = (int)((ch->high_ns * 100 + total / 2) / total);
    update_outputs(ch);
  }
}

// IN pin change: direction may have changed
static void on_input_change(void *user_data, pin_t pin, uint32_t value) {
  update_outputs((channel_t *)user_data);
}

// EN has not toggled for a while -> it is a steady level (jumper / digitalWrite)
// Also applies the EN jumper control (checked every watchdog tick, 10 ms).
static void check_steady(channel_t *ch, uint64_t now, bool force) {
  bool jumper = jumper_fitted(ch);
  if (jumper != ch->jumper_was || force) {
    if (jumper != ch->jumper_was || jumper)
      printf("L298N %s: EN jumper %s\n", ch->name,
             jumper ? "ON (always enabled)" : "OFF (EN from Arduino pin)");
    ch->jumper_was = jumper;
    force = true;               // re-read the EN level straight away
  }
  if (jumper) {
    ch->duty = 100;
    ch->high_ns = ch->low_ns = 0;
    ch->have_rise = ch->have_fall = false;
    update_outputs(ch);
    return;
  }

  if (!force && now - ch->last_edge < PWM_TIMEOUT_NS) {
    update_outputs(ch);   // still PWM - just pick up any supply voltage change
    return;
  }
  ch->duty = pin_read(ch->en) ? 100 : 0;
  ch->high_ns = ch->low_ns = 0;
  ch->have_rise = ch->have_fall = false;
  update_outputs(ch);
}

static void on_watchdog(void *user_data) {
  chip_state_t *chip = (chip_state_t *)user_data;
  uint64_t now = get_sim_nanos();
  check_steady(&chip->a, now, false);
  check_steady(&chip->b, now, false);
  draw_header(chip);
}

// ---------------------------------------------------------------------------

static void channel_init(chip_state_t *chip, uint8_t side, channel_t *ch, const char *name,
                         uint32_t supply_attr, uint32_t drop_attr, uint32_t jumper_attr,
                         const char *en, const char *in_a, const char *in_b,
                         const char *out_a, const char *out_b) {
  ch->chip  = chip;
  ch->side  = side;
  ch->name  = name;
  ch->en    = pin_init(en,    INPUT);
  ch->in_a  = pin_init(in_a,  INPUT);
  ch->in_b  = pin_init(in_b,  INPUT);
  ch->out_a = pin_init(out_a, ANALOG);
  ch->out_b = pin_init(out_b, ANALOG);
  ch->supply_attr = supply_attr;
  ch->drop_attr   = drop_attr;
  ch->jumper_attr = jumper_attr;
  ch->last_dir = -2;   // force first write

  const pin_watch_config_t en_watch = {
    .edge = BOTH,
    .pin_change = on_enable_change,
    .user_data = ch,
  };
  pin_watch(ch->en, &en_watch);

  const pin_watch_config_t in_watch = {
    .edge = BOTH,
    .pin_change = on_input_change,
    .user_data = ch,
  };
  pin_watch(ch->in_a, &in_watch);
  pin_watch(ch->in_b, &in_watch);
}

void chip_init(void) {
  printf("*** L298N chip initialising...\n");
  chip_state_t *chip = calloc(1, sizeof(chip_state_t));   // zeroed state

  // 5 V pins for the enable jumpers (wire ENA_5V -> ENA to "fit the jumper")
  chip->ena_5v = pin_init("ENA_5V", OUTPUT_HIGH);
  chip->enb_5v = pin_init("ENB_5V", OUTPUT_HIGH);

  chip->vcc     = pin_init("VCC",     INPUT);
  chip->gnd     = pin_init("GND",     INPUT);
  chip->motor_v = pin_init("MOTOR_V", INPUT);

  chip->framebuffer = framebuffer_init(&chip->fb_w, &chip->fb_h);
  printf("L298N display %d x %d\n", chip->fb_w, chip->fb_h);
  draw_board(chip);

  uint32_t supply = attr_init_float("supplyVoltage", DEFAULT_SUPPLY_V);
  uint32_t drop   = attr_init_float("voltageDrop",   DEFAULT_DROP_V);
  printf("L298N supply %.1f V, drop %.1f V\n",
         attr_read_float(supply), attr_read_float(drop));

  // EN jumpers: 0 = removed (default, EN driven by the Arduino), 1 = fitted
  uint32_t jumper_a = attr_init_float("jumperENA", 0);
  uint32_t jumper_b = attr_init_float("jumperENB", 0);

  channel_init(chip, 0, &chip->a, "A", supply, drop, jumper_a, "ENA", "IN1", "IN2", "M1", "M2");
  channel_init(chip, 1, &chip->b, "B", supply, drop, jumper_b, "ENB", "IN3", "IN4", "M3", "M4");

  // initial state (picks up the jumpers straight away)
  check_steady(&chip->a, 0, true);
  check_steady(&chip->b, 0, true);
  draw_header(chip);

  const timer_config_t wd_config = {
    .callback = on_watchdog,
    .user_data = chip,
  };
  chip->watchdog = timer_init(&wd_config);
  timer_start(chip->watchdog, WATCHDOG_US, true);
}
