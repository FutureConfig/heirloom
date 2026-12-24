#pragma once
// An immediate-mode UI on Direct2D. The window is a DirectComposition visual over a flip-model
// swap chain with premultiplied alpha, so Windows 11's Mica backdrop shows wherever the UI is
// transparent. Everything is drawn in DIPs; one render thread draws whenever something changed
// and every refresh while anything is moving.
#include "util.h"

#include <d2d1_3.h>
#include <d3d11_4.h>
#include <dwrite_3.h>
#include <wrl/client.h>

namespace ui {

using Microsoft::WRL::ComPtr;
using Color = D2D1_COLOR_F;

struct R {
  float x = 0, y = 0, w = 0, h = 0;
  bool has(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
  float r() const { return x + w; }
  float b() const { return y + h; }
  float cx() const { return x + w * 0.5f; }
  float cy() const { return y + h * 0.5f; }
  R inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
  R inset(float dx, float dy) const { return {x + dx, y + dy, w - 2 * dx, h - 2 * dy}; }
  D2D1_RECT_F d2d() const { return D2D1::RectF(x, y, x + w, y + h); }
  bool intersects(const R& o) const { return x < o.r() && o.x < r() && y < o.b() && o.y < b(); }
};

Color col(uint32_t rgb, float a = 1.f);
Color mix(const Color& a, const Color& b, float t);
Color alpha(Color c, float a);

namespace pal {
constexpr uint32_t bg = 0x0E1118, surface = 0x161A24, surface2 = 0x1D222E, surface3 = 0x242A38, ink = 0xE9ECF3,
                   ink2 = 0x98A1B4, ink3 = 0x6E7688, rule = 0x252B39, accent = 0xFF7C3D, accentDim = 0x2E1B12,
                   signal = 0x48C4E4, signalDim = 0x10262E, good = 0x4DD98A, warn = 0xFFB020, bad = 0xFF5D6C;
}

enum Font { F_SMALL, F_BODY, F_BOLD, F_SUB, F_H2, F_TITLE, F_HUGE, F_CAPS, F_MONO, F_COUNT };

// ---- device ---------------------------------------------------------------------------------
struct Gfx {
  ComPtr<ID3D11Device> d3d;
  ComPtr<ID3D11DeviceContext> d3dCtx;
  ComPtr<ID2D1Factory1> factory;
  ComPtr<ID2D1Device> dev;
  ComPtr<ID2D1DeviceContext> dc;
  ComPtr<IDWriteFactory3> dw;
  ComPtr<ID2D1SolidColorBrush> brush;
  float scale = 1;         // pixels per DIP
  float W = 0, H = 0;      // client size in DIPs
  UINT pw = 0, ph = 0;
  bool mica = false;       // the backdrop shows through transparent pixels
  uint32_t frame = 0;
};
extern Gfx G;

bool init(HWND hwnd);
void shutdown();
/** Call when WM_SIZE / DPI change arrives (any thread); applied at the next begin(). */
void requestResize(UINT w, UINT h);
/** Starts a frame; false if there is nothing to draw on (minimised, device lost). */
bool begin();
/** Presents. Returns false if the device was lost (it is recreated). */
bool end();
/** Saves the next frame to a 32-bit BMP at `path` (for --shot); `done` is set once written. */
void captureNextFrame(const std::wstring& path, std::atomic<bool>* done);
/** Device was recreated: anything holding bitmaps must drop them. */
extern uint32_t g_deviceGen;

// ---- drawing --------------------------------------------------------------------------------
void clear(const Color& c);
void fill(const R& r, const Color& c);
void rfill(const R& r, float rad, const Color& c);
void rstroke(const R& r, float rad, const Color& c, float w = 1.f);
void line(float x1, float y1, float x2, float y2, const Color& c, float w = 1.f);
void circle(float cx, float cy, float rad, const Color& c);
void ring(float cx, float cy, float rad, const Color& c, float w = 1.f);
void vgrad(const R& r, const Color& top, const Color& bottom);
void pushClip(const R& r);
void popClip();
void pushOpacity(float o);  // a layer at opacity o for what follows
void popOpacity();
/** Aspect-fill `bmp` into r (cropped to the centre), rounded corners, at opacity. */
void imageCover(ID2D1Bitmap* bmp, const R& r, float rad, float opacity);
/** Draws the part of bmp at `src` (0..1 of its width and height) into r, rounded (r.w/2 for a circle). */
void imageRegion(ID2D1Bitmap* bmp, float sx, float sy, float sw, float sh, const R& r, float rad, float opacity);
/** Draw `src` region of bmp into dest with given interpolation. */
void image(ID2D1Bitmap* bmp, const R& dest, float opacity, bool smooth = true);
/** A soft shadow under a card. */
void shadow(const R& r, float rad, float spread, float strength);

// ---- text -----------------------------------------------------------------------------------
/** Draws one line; align 0 left, 1 centre, 2 right. Returns the width. */
float text(float x, float y, int font, const Color& c, const std::string& s, int align = 0);
float textW(int font, const std::string& s);
float lineH(int font);
/** Text cut to fit maxW with an ellipsis. */
const std::string& fit(int font, const std::string& s, float maxW);
/** Wrapped text in a box; returns the height used. Draws only if `draw`. */
float para(const R& r, int font, const Color& c, const std::string& s, bool draw = true);
/** A Segoe Fluent Icons glyph centred at (cx, cy). */
void icon(float cx, float cy, wchar_t glyph, float size, const Color& c);

// ---- input ----------------------------------------------------------------------------------
struct Click {
  float x, y;       // where it was released
  float px, py;     // where it was pressed
  int button;       // 0 left, 1 right
  bool dbl;
  bool shift, ctrl;
};
struct Input {
  float mx = -1e5f, my = -1e5f;
  float wheel = 0;         // notches this frame (positive = up)
  bool down = false;       // left button held
  float downX = 0, downY = 0;
  bool pressedNow = false; // went down this frame
  bool shift = false, ctrl = false, alt = false;
  std::vector<Click> clicks;
  std::vector<int> keys;   // VK codes pressed this frame
  std::wstring chars;      // typed text
  bool moved = false;
};
extern Input in;
/** Called on the window thread. */
void onMouseMove(float x, float y);
void onButton(int button, bool down, bool dbl, float x, float y);
void onWheel(float notches);
void onKey(int vk);
void onChar(wchar_t c);
void onLeave();
/** Takes this frame's input (render thread). */
void takeInput();

/** Input goes to the top layer only (0 = page, higher = over it). */
void setTopLayer(int l);
void setLayer(int l);
int layer();
bool active();
bool hover(const R& r);
/** Left click released inside r, having been pressed inside r. Consumed. */
bool clicked(const R& r, Click* out = nullptr);
bool rightClicked(const R& r, Click* out = nullptr);
/** The left button went down in r and is still held. */
bool dragging(const R& r);
bool keyPressed(int vk);  // consumed
/** The pointer shape wanted this frame (IDC_*); the window thread applies it. */
void cursor(LPCWSTR shape);
LPCWSTR cursorWanted();
bool anyClickOutside(const R& r);

// ---- animation ------------------------------------------------------------------------------
/** Eases towards target, frame-rate independent; `rate` per second. Keeps frames coming until settled. */
float anim(uint64_t id, float target, float rate = 16.f, float epsilon = 0.001f);
void animSet(uint64_t id, float value);
float dt();
double now();
/** Something is moving: draw another frame after this one. */
void keepAnimating();
bool animating();
uint64_t hid(const char* s, uint64_t salt = 0);
uint64_t hidp(const void* p, uint64_t salt = 0);

// ---- widgets --------------------------------------------------------------------------------
enum BtnStyle { B_GHOST, B_PLAIN, B_PRIMARY, B_DANGER };
bool button(const R& r, const std::string& label, int style = B_PLAIN, wchar_t glyph = 0, bool enabled = true);
bool iconButton(const R& r, wchar_t glyph, const std::string& tip = "", bool on = false, float size = 16);
/** Segmented control; returns the index clicked or -1. */
int segmented(const R& r, const std::vector<std::string>& items, int cur);
bool checkbox(const R& r, const std::string& label, bool& v);
bool radio(const R& r, const std::string& label, bool on);
void spinner(float cx, float cy, float rad, const Color& c);
void progressBar(const R& r, float frac, const Color& c);
void tooltip(const std::string& s);
void drawTooltip();

struct TextField {
  std::wstring w;
  size_t caret = 0;        // in UTF-16 units
  bool all = false;        // all selected
  bool focused = false;
  bool password = false;
  double blink = 0;
  std::string value() const { return cr::utf8(w); }
  void set(const std::string& s) { w = cr::wide(s); caret = w.size(); all = false; }
};
/** Returns true if the text changed. Click focuses; Esc/Enter are left to the caller. */
bool textField(TextField& f, const R& r, const std::string& placeholder, wchar_t glyph = 0);

/** A popup menu anchored at r; call every frame while open. Returns the index chosen, -1 none, -2 dismissed. */
int menu(const R& anchor, const std::vector<std::string>& items, int checked, float width = 200);

// Fluent icon code points (Segoe Fluent Icons / Segoe MDL2 Assets).
namespace ic {
constexpr wchar_t phone = 0xE8EA, folder = 0xE8B7, pc = 0xE977, laptop = 0xE7F8, photo = 0xEB9F, video = 0xE714,
                  search = 0xE721, settings = 0xE713, refresh = 0xE72C, down = 0xE70D, up = 0xE70E, back = 0xE72B,
                  forward = 0xE72A, left = 0xE76B, right = 0xE76C, info = 0xE946, share = 0xEDE1, download = 0xE896,
                  play = 0xE768, pause = 0xE769, close = 0xE711, add = 0xE710, heart = 0xEB51, heartFill = 0xEB52,
                  people = 0xE716, person = 0xE77B, pin = 0xE81D, camera = 0xE722, filter = 0xE71C, sort = 0xE8CB,
                  grid = 0xF0E2, zoomIn = 0xE8A3, zoomOut = 0xE71F, check = 0xE73E, checkCircle = 0xEC61,
                  library = 0xE8F1, album = 0xE7AA, edit = 0xE70F, selfie = 0xE8B8, screenshot = 0xF7ED,
                  pano = 0xE7AD, burst = 0xE8B9, raw = 0xE91B, all = 0xE80A, open = 0xE8A7, copy = 0xE8C8,
                  lock = 0xE72E, warning = 0xE7BA, eject = 0xF847, more = 0xE712, volume = 0xE767, mute = 0xE74F,
                  liveRing = 0xF5B0, tag = 0xE8EC, star = 0xE734, globe = 0xE774, details = 0xE8FD, export_ = 0xEDE1,
                  chevronRight = 0xE76C, hide = 0xED1A, select = 0xE762, slideshow = 0xE786, airplane = 0xE709,
                  stopwatch = 0xE916, clock = 0xE917, monitor = 0xE7F4, cube = 0xE7B8, trash = 0xE74D, shared = 0xE72D,
                  calendar = 0xE787, app = 0xE71D, eye = 0xE890;
}

}  // namespace ui
