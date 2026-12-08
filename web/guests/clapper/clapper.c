// Clapper: a small original game, written for the Pendulum page to run
// inside the engine. A bell clapper hangs from a carriage on a rail; slide
// the carriage and reel the cord to swing the clapper into the bells. A
// strike only rings if the clapper is moving fast enough, and quick strikes
// in a row build a combo (worth up to five points a strike).
//
// How it talks to the page (web/guests/README.md):
//   - input: one byte of standard input per frame, read with a raw WASI
//     fd_read in read_input() (bit 0 left, 1 right, 2 reel in, 3 reel out,
//     6 autopilot). 0xFF, or no byte at all, ends the game. Because input
//     is a host call, every byte is in the recording, so a replay is exact.
//   - output: an 8-bit indexed framebuffer, `screen`, drawn in place every
//     frame; the page maps the indices to colours. `game` holds the state.
//     Both are exported as globals holding their addresses (-Wl,--export).
//   - time: a fixed step of 1/60 s per frame. No clock, no randomness from
//     the host: the bells' positions come from a seeded generator, so the
//     only thing that changes a run is its input.
#include <stddef.h>
#include <stdint.h>
#include <wasi/api.h>

#define W 192
#define H 128
#define RAIL_Y 9
#define BELLS 3
#define SPARKS 24
#define RINGS 4

enum {
  C_EMPTY = 0,
  C_TRAIL1 = 1,  // 1..7: the fading trail, dimmest first
  C_TRAIL7 = 7,
  C_CORD = 8,
  C_CARRIAGE = 9,
  C_CLAPPER = 10,
  C_BELL = 11,
  C_RING = 12,
  C_TEXT = 13,
  C_RAIL = 14,
  C_SPARK = 15,
};

enum { IN_LEFT = 1, IN_RIGHT = 2, IN_REEL_IN = 4, IN_REEL_OUT = 8, IN_AUTO = 64, IN_QUIT = 255 };

typedef struct {
  float x, y;
  int32_t ringing;  // frames left of the ring animation; 0 = hanging still
  int32_t hits;
} Bell;

typedef struct {
  float x, y, vx, vy;
  int32_t life;
} Spark;

typedef struct {
  float x, y;
  int32_t age;  // < 0: unused
} Ring;

typedef struct {
  uint32_t magic;       // "CLAP"
  uint32_t frame;       // frames drawn so far
  uint32_t score;
  uint32_t combo;       // strikes in a row, each within the combo window
  uint32_t best_combo;
  uint32_t combo_timer; // frames left in which the next strike extends the combo
  uint32_t input;       // this frame's input byte
  uint32_t rng;         // the generator's state
  float carriage_x, carriage_v;
  float cord;           // cord length in pixels
  float angle, spin;    // the clapper's angle from vertical (radians) and its rate
  float clapper_x, clapper_y;
  float speed;          // the clapper's speed, pixels per second
  Bell bells[BELLS];
  Spark sparks[SPARKS];
  Ring rings[RINGS];
  float trail_x, trail_y;  // where the clapper was last frame (Verlet's last position; the trail starts there)
} Game;

// The page reads these fields by offset (web/guests/guests.json); a change
// here that moves one must change it there.
_Static_assert(offsetof(Game, score) == 8, "score offset");
_Static_assert(offsetof(Game, combo) == 12, "combo offset");
_Static_assert(offsetof(Game, carriage_x) == 32, "carriage_x offset");
_Static_assert(offsetof(Game, cord) == 40, "cord offset");
_Static_assert(offsetof(Game, angle) == 44, "angle offset");
_Static_assert(offsetof(Game, clapper_x) == 52, "clapper_x offset");
_Static_assert(offsetof(Game, bells) == 64, "bells offset");
_Static_assert(sizeof(Game) == 648, "the size guests.json gives for game");

Game game;
uint8_t screen[W * H];

static const float kDt = 1.0f / 60.0f;
static const float kGravity = 420.0f;

// ---- small helpers ----

static uint32_t next_random(void) {
  // xorshift32: deterministic, seeded in main().
  uint32_t x = game.rng;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  game.rng = x;
  return x;
}

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// sin and cos by a short polynomial: small, deterministic, good enough to swing by.
static float wrap_pi(float a) {
  while (a > 3.14159265f) a -= 6.2831853f;
  while (a < -3.14159265f) a += 6.2831853f;
  return a;
}
static float sine(float a) {
  a = wrap_pi(a);
  const float a2 = a * a;
  return a * (1.0f - a2 / 6.0f * (1.0f - a2 / 20.0f * (1.0f - a2 / 42.0f * (1.0f - a2 / 72.0f))));
}
static float cosine(float a) { return sine(a + 1.5707963f); }

static float root(float v) {
  if (v <= 0) return 0;
  float r = v > 1 ? v : 1;
  for (int i = 0; i < 12; ++i) r = 0.5f * (r + v / r);
  return r;
}

// ---- drawing: every pixel the page shows is written by one of these ----

static inline void plot(int x, int y, uint8_t c) {
  if ((unsigned)x < W && (unsigned)y < H) screen[y * W + x] = c;
}

// Fades the trail one shade and clears everything else, four pixels at a time.
__attribute__((noinline)) static void fade_screen(void) {
  uint32_t* p = (uint32_t*)screen;
  for (int i = 0; i < W * H / 4; ++i) {
    uint32_t v = p[i];
    if (v == 0) continue;
    uint32_t out = 0;
    for (int k = 0; k < 4; ++k) {
      uint32_t b = (v >> (8 * k)) & 0xff;
      b = (b >= C_TRAIL1 + 1 && b <= C_TRAIL7) ? b - 1 : 0;
      out |= b << (8 * k);
    }
    p[i] = out;
  }
}

__attribute__((noinline)) static void draw_disc(int cx, int cy, int r, uint8_t c) {
  for (int y = -r; y <= r; ++y)
    for (int x = -r; x <= r; ++x)
      if (x * x + y * y <= r * r + r) plot(cx + x, cy + y, c);
}

__attribute__((noinline)) static void draw_circle(int cx, int cy, int r, uint8_t c) {
  int x = r, y = 0, err = 1 - r;
  while (x >= y) {
    plot(cx + x, cy + y, c); plot(cx + y, cy + x, c);
    plot(cx - y, cy + x, c); plot(cx - x, cy + y, c);
    plot(cx - x, cy - y, c); plot(cx - y, cy - x, c);
    plot(cx + y, cy - x, c); plot(cx + x, cy - y, c);
    ++y;
    if (err < 0) err += 2 * y + 1;
    else { --x; err += 2 * (y - x) + 1; }
  }
}

__attribute__((noinline)) static void draw_line(int x0, int y0, int x1, int y1, uint8_t c) {
  int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
  int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  for (;;) {
    plot(x0, y0, c);
    if (x0 == x1 && y0 == y1) break;
    int e2 = 2 * err;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
  }
}

// A 3x5 font for the digits and "x".
static const uint16_t kGlyphs[11] = {
  0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF, 0x0AA8,
};

__attribute__((noinline)) static void draw_glyph(int x, int y, int g, uint8_t c) {
  const uint16_t bits = kGlyphs[g];
  for (int row = 0; row < 5; ++row)
    for (int col = 0; col < 3; ++col)
      if (bits & (1u << (14 - (row * 3 + col)))) plot(x + col, y + row, c);
}

__attribute__((noinline)) static void draw_number(int right, int y, uint32_t n, uint8_t c) {
  int x = right - 3;
  do {
    draw_glyph(x, y, (int)(n % 10), c);
    n /= 10;
    x -= 4;
  } while (n);
}

__attribute__((noinline)) static void draw_bell(const Bell* b) {
  const int cx = (int)b->x, cy = (int)b->y;
  int shake = 0;
  if (b->ringing) shake = (b->ringing & 2) ? 1 : -1;
  // A bell: a dome, a flared lip, a knob on top.
  for (int y = -5; y <= 3; ++y) {
    const int half = y < -2 ? 2 + (y + 5) / 2 : y < 2 ? 3 + (y + 2) / 3 : 5;
    for (int x = -half; x <= half; ++x) plot(cx + x + shake, cy + y, b->ringing ? C_RING : C_BELL);
  }
  plot(cx + shake, cy - 6, C_BELL);
  plot(cx + shake, cy + 4, C_CLAPPER);
}

// ---- the game ----

__attribute__((noinline)) static void place_bell(Bell* b) {
  for (int tries = 0; tries < 16; ++tries) {
    b->x = 16.0f + (float)(next_random() % (W - 32));
    b->y = 46.0f + (float)(next_random() % (H - 58));
    float dx = b->x - game.clapper_x, dy = b->y - game.clapper_y;
    if (dx * dx + dy * dy > 40.0f * 40.0f) break;  // not right on top of the clapper
  }
  b->ringing = 0;
}

__attribute__((noinline)) static void ring_bell(Bell* b) {
  b->ringing = 18;
  b->hits += 1;
  game.combo = game.combo_timer ? game.combo + 1 : 1;
  game.combo_timer = 150;
  game.score += game.combo < 5 ? game.combo : 5;
  if (game.combo > game.best_combo) game.best_combo = game.combo;
  for (int i = 0; i < RINGS; ++i)
    if (game.rings[i].age < 0) {
      game.rings[i] = (Ring){b->x, b->y, 0};
      break;
    }
  for (int i = 0, made = 0; i < SPARKS && made < 8; ++i) {
    Spark* s = &game.sparks[i];
    if (s->life > 0) continue;
    const float a = (float)(next_random() % 628) / 100.0f;
    const float v = 40.0f + (float)(next_random() % 60);
    *s = (Spark){b->x, b->y, cosine(a) * v, sine(a) * v - 30.0f, 24 + (int32_t)(next_random() % 16)};
    ++made;
  }
}

// What the autopilot presses: steer the carriage so the clapper swings
// through the nearest bell, and reel the cord to its height.
static uint32_t autopilot(void) {
  const Bell* target = &game.bells[0];
  float best = 1e9f;
  for (int i = 0; i < BELLS; ++i) {
    const Bell* b = &game.bells[i];
    if (b->ringing) continue;
    const float dx = b->x - game.clapper_x, dy = b->y - game.clapper_y;
    const float d = dx * dx + dy * dy;
    if (d < best) { best = d; target = b; }
  }
  uint32_t in = 0;
  const float want_cord = clampf(target->y - RAIL_Y, 22.0f, 106.0f);
  if (game.cord < want_cord - 3) in |= IN_REEL_OUT;
  if (game.cord > want_cord + 3) in |= IN_REEL_IN;
  // Lead the swing: aim the carriage past the bell, on the side away from the clapper.
  const float lead = target->x + (target->x > game.clapper_x ? 26.0f : -26.0f);
  const float err = lead - game.carriage_x - game.carriage_v * 0.25f;
  if (err > 4) in |= IN_RIGHT;
  if (err < -4) in |= IN_LEFT;
  return in;
}

__attribute__((noinline)) static void update(uint32_t in) {
  if (in & IN_AUTO) in = autopilot();
  // The carriage: pushed by the input, slowed by friction, stopped by the ends of the rail.
  float push = 0;
  if (in & IN_LEFT) push -= 900.0f;
  if (in & IN_RIGHT) push += 900.0f;
  const float accel = push - game.carriage_v * 3.0f;
  game.carriage_v += accel * kDt;
  game.carriage_x += game.carriage_v * kDt;
  if (game.carriage_x < 10) { game.carriage_x = 10; game.carriage_v = 0; }
  if (game.carriage_x > W - 11) { game.carriage_x = W - 11; game.carriage_v = 0; }

  // The cord: reel in to swing faster, out to reach lower bells.
  if (in & IN_REEL_IN) game.cord -= 60.0f * kDt;
  if (in & IN_REEL_OUT) game.cord += 60.0f * kDt;
  game.cord = clampf(game.cord, 20.0f, 108.0f);

  // The clapper: Verlet integration (position and last position), then the
  // cord pulls it back to its length from the carriage, then the walls of
  // the case. Moving the carriage is what sets it swinging.
  const float px = game.clapper_x, py = game.clapper_y;
  float nx = px + (px - game.trail_x) * 0.997f;
  float ny = py + (py - game.trail_y) * 0.997f + kGravity * kDt * kDt;
  const float dx = nx - game.carriage_x, dy = ny - RAIL_Y;
  const float d = root(dx * dx + dy * dy);
  if (d > 0.001f) {
    nx = game.carriage_x + dx * (game.cord / d);
    ny = RAIL_Y + dy * (game.cord / d);
  }
  float lx = px, ly = py;  // the position the next step's velocity is measured from
  if (nx < 4) { nx = 4; lx = nx + (nx - px) * 0.6f; }
  if (nx > W - 5) { nx = W - 5; lx = nx + (nx - px) * 0.6f; }
  if (ny < RAIL_Y + 4) { ny = RAIL_Y + 4; ly = ny + (ny - py) * 0.6f; }
  if (ny > H - 5) { ny = H - 5; ly = ny + (ny - py) * 0.6f; }
  const float vx = (nx - px) / kDt, vy = (ny - py) / kDt;
  game.speed = root(vx * vx + vy * vy);
  game.trail_x = lx;
  game.trail_y = ly;
  game.clapper_x = nx;
  game.clapper_y = ny;
  // the cord's angle from vertical, for anyone watching (sin of it, times the length, is dx)
  const float sx = (nx - game.carriage_x) / game.cord;
  const float old_angle = game.angle;
  game.angle = sx * (1.0f + sx * sx * (0.1667f + sx * sx * 0.075f));  // asin, enough for a display
  game.spin = (game.angle - old_angle) / kDt;

  // Strikes: a bell only rings if the clapper is moving.
  if (game.combo_timer) --game.combo_timer;
  else game.combo = 0;
  for (int i = 0; i < BELLS; ++i) {
    Bell* b = &game.bells[i];
    if (b->ringing) {
      if (--b->ringing == 0) place_bell(b);
      continue;
    }
    const float dx = b->x - nx, dy = b->y - ny;
    if (dx * dx + dy * dy < 9.0f * 9.0f && game.speed > 70.0f) ring_bell(b);
  }
  for (int i = 0; i < SPARKS; ++i) {
    Spark* s = &game.sparks[i];
    if (s->life <= 0) continue;
    s->vy += 160.0f * kDt;
    s->x += s->vx * kDt;
    s->y += s->vy * kDt;
    --s->life;
  }
  for (int i = 0; i < RINGS; ++i)
    if (game.rings[i].age >= 0 && ++game.rings[i].age > 16) game.rings[i].age = -1;
}

__attribute__((noinline)) static void render(void) {
  fade_screen();
  for (int x = 4; x < W - 4; ++x) plot(x, RAIL_Y - 2, C_RAIL);
  const int cx = (int)game.carriage_x, px = (int)game.clapper_x, py = (int)game.clapper_y;
  for (int i = 0; i < SPARKS; ++i) {
    const Spark* s = &game.sparks[i];
    if (s->life > 0) {
      plot((int)s->x, (int)s->y, C_TRAIL7);
      plot((int)s->x, (int)s->y - 1, C_SPARK);
    }
  }
  // the trail: a thick stroke from last frame's position; it fades one shade a frame
  const int tx = (int)game.trail_x, ty = (int)game.trail_y;
  for (int o = -1; o <= 1; ++o) {
    draw_line(tx + o, ty, px + o, py, C_TRAIL7);
    draw_line(tx, ty + o, px, py + o, C_TRAIL7);
  }
  for (int i = 0; i < BELLS; ++i) draw_bell(&game.bells[i]);
  for (int i = 0; i < RINGS; ++i)
    if (game.rings[i].age >= 0) draw_circle((int)game.rings[i].x, (int)game.rings[i].y, 6 + game.rings[i].age, C_RING);
  draw_line(cx, RAIL_Y, px, py, C_CORD);
  for (int x = -4; x <= 4; ++x) {
    plot(cx + x, RAIL_Y - 1, C_CARRIAGE);
    plot(cx + x, RAIL_Y, C_CARRIAGE);
  }
  draw_disc(px, py, 4, C_CLAPPER);
  draw_number(W - 4, 1, game.score, C_TEXT);
  if (game.combo > 1) {
    draw_glyph(4, 1, 10, C_TEXT);
    draw_number(4 + 4 + 4 * (game.combo > 9 ? 2 : 1), 1, game.combo, C_TEXT);
  }
  ++game.frame;
}

// The frame boundary: the page puts a breakpoint here and pushes the
// frame's input byte before letting the program read it.
__attribute__((noinline)) static int read_input(uint32_t* out) {
  uint8_t byte = 0;
  __wasi_iovec_t iov = {&byte, 1};
  __wasi_size_t got = 0;
  if (__wasi_fd_read(0, &iov, 1, &got) != 0 || got == 0) return 0;  // no input: the end
  *out = byte;
  return byte != IN_QUIT;
}

int main(void) {
  game.magic = 0x50414c43;  // "CLAP"
  game.rng = 0x9e3779b9u;
  game.carriage_x = W / 2;
  game.cord = 64;
  game.angle = 0.9f;
  game.clapper_x = game.carriage_x + game.cord * sine(game.angle);
  game.clapper_y = RAIL_Y + game.cord * cosine(game.angle);
  game.trail_x = game.clapper_x;
  game.trail_y = game.clapper_y;
  for (int i = 0; i < RINGS; ++i) game.rings[i].age = -1;
  for (int i = 0; i < BELLS; ++i) place_bell(&game.bells[i]);
  render();
  while (read_input(&game.input)) {
    update(game.input);
    render();
  }
  return 0;
}
