// SPDX-FileCopyrightText: 2026 The DOSBox Staging Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include "sea2_hd.h"
#include "sea2_glyph_map.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cpu/registers.h"
#include "dosbox.h"
#include "hardware/input/mouse.h"
#include "hardware/memory.h"
#include "hardware/video/vga.h"
#include "utils/bgrx8888.h"
#include "utils/string_utils.h"

#include <SDL_image.h>

// 这一像素是否被一扇"比 order 更晚画出来"的有效窗口盖住。窗口状态定义在
// 文件后半段，这里先给出声明，供前半段的数字识别使用。
bool sea2_hd_window_covers(int x, int y, uint32_t order);

// 数字格是否被"跨在格子上、比它晚画的窗口"盖住。承载它的窗口不算遮挡
// （数字是窗口的内容）。实现在窗口模块里，那里才有窗口表。
bool ascii_window_occluded(int x_fb, int y_fb, int cell_x, int cell_y,
                           uint32_t cell_order);

// 追踪转储（sea2_*.txt）统一写到 tools/traces/，避免散落在运行目录（项目根）下。
std::FILE* sea2_trace_fopen(const char* name, const char* mode)
{
	static bool dir_ready = false;
	if (!dir_ready) {
		std::error_code ec;
		std::filesystem::create_directories("tools/traces", ec);
		dir_ready = true;
	}
	const auto path = std::filesystem::path("tools/traces") / name;
	return std::fopen(path.string().c_str(), mode);
}

// ---------------------------------------------------------------------------
// 窗口识别插桩（默认关闭）
// 只在环境变量 SEA2HD_TRACE=1 时启用；关闭时每个事件点只做一次 bool 判断。
// 事件按"每个候选 / 窗口一次状态变化"记录，不做逐像素扫描，不会像早期的
// 全网格探针那样拖慢帧率。日志写到 tools/traces/window_events.txt。
// ---------------------------------------------------------------------------
unsigned long long sea2_hd_frame_index = 0;

// ---------------------------------------------------------------------------
// 是/否框的像素级矩形（来自 YESNO 检测器）。
//
// 这个矩形属于第4层覆盖物：高清素材整块不透明、在整个合成链最后绘制。
// 它不是一个"游戏窗口"——写追踪把它登记成窗口后，window_restore_pixels 会
// 每帧把盒区底图写回 4 倍原像素（关框后残留低清框），window_mask 还会否决
// 盒区内的底图记账。第1层环带判定与第2层窗口恢复都用下面这组接口把它摘出去。
// ---------------------------------------------------------------------------
int sea2_yesno_rect_x                    = -1;
int sea2_yesno_rect_y                    = -1;
int sea2_yesno_rect_w                    = 0;
int sea2_yesno_rect_h                    = 0;
unsigned long long sea2_yesno_rect_frame = 0;

// 检测失败后矩形再保留几帧：第1层先于检测器运行，环带判定读到的是上一帧的
// 矩形；关框后也要用它把写追踪留下的矩形记录摘掉。
constexpr int Sea2YesNoRectHoldFrames = 3;
// 盒外要处理的环带宽度。是/否框会让自身颜色变成"覆盖物色"，框外同色的
// 底图元素（头像装饰外框、面板横线）会跟着掉回 4 倍原像素。
constexpr int Sea2YesNoRingMargin = 6;

bool sea2_yesno_rect_known()
{
	return sea2_yesno_rect_x >= 0 && sea2_yesno_rect_y >= 0 &&
	       sea2_yesno_rect_w > 0 && sea2_yesno_rect_h > 0 &&
	       sea2_hd_frame_index - sea2_yesno_rect_frame <=
	               static_cast<unsigned long long>(Sea2YesNoRectHoldFrames);
}

// 这个矩形是不是就是上文记录的是/否框。YESNO 检测器给的是像素级精确矩形，
// 写追踪抽出的候选会被它校正（YESNOSNAP），所以允许 8px 误差。不校验时效：
// 关框后正是靠上一次的矩形把残留窗口记录摘掉。
bool sea2_yesno_rect_close_to(const int x, const int y, const int width,
                              const int height)
{
	if (sea2_yesno_rect_x < 0 || sea2_yesno_rect_y < 0 ||
	    sea2_yesno_rect_w <= 0 || sea2_yesno_rect_h <= 0) {
		return false;
	}
	return std::abs(x - sea2_yesno_rect_x) <= 8 &&
	       std::abs(y - sea2_yesno_rect_y) <= 8 &&
	       std::abs(width - sea2_yesno_rect_w) <= 8 &&
	       std::abs(height - sea2_yesno_rect_h) <= 8;
}

// 盒矩形外扩 Sea2YesNoRingMargin 的那一圈（不含盒内）。盒内由高清素材整块
// 盖住，只有盒外这一圈才是"框外底图"。
bool sea2_yesno_ring_pixel(const int x, const int y)
{
	if (!sea2_yesno_rect_known()) {
		return false;
	}
	if (x < sea2_yesno_rect_x - Sea2YesNoRingMargin ||
	    x >= sea2_yesno_rect_x + sea2_yesno_rect_w + Sea2YesNoRingMargin ||
	    y < sea2_yesno_rect_y - Sea2YesNoRingMargin ||
	    y >= sea2_yesno_rect_y + sea2_yesno_rect_h + Sea2YesNoRingMargin) {
		return false;
	}
	return x < sea2_yesno_rect_x || x >= sea2_yesno_rect_x + sea2_yesno_rect_w ||
	       y < sea2_yesno_rect_y || y >= sea2_yesno_rect_y + sea2_yesno_rect_h;
}

void sea2_trace_event(const char* fmt, ...)
{
	static int enabled     = -1;
	static std::FILE* file = nullptr;
	if (enabled < 0) {
		const char* env = std::getenv("SEA2HD_TRACE");
		enabled = (env != nullptr && *env != '\0' && *env != '0') ? 1 : 0;
		// 从快捷方式启动时环境变量常常带不进来。在 exe 同目录放一个空文件
		// sea2_trace_on 同样可以打开插桩。
		if (enabled == 0) {
			char* base = SDL_GetBasePath();
			if (base != nullptr) {
				std::error_code ec;
				if (std::filesystem::exists(
				            std::string(base) + "sea2_trace_on", ec)) {
					enabled = 1;
				}
				SDL_free(base);
			}
		}
	}
	if (enabled == 0) {
		return;
	}
	if (file == nullptr) {
		// 固定写到 exe 同目录，避免因为工作目录不同而找不到日志。
		char* base = SDL_GetBasePath();
		if (base != nullptr) {
			const std::string path = std::string(base) + "sea2_window_events.txt";
			file = std::fopen(path.c_str(), "w");
			SDL_free(base);
		}
		if (file == nullptr) {
			file = sea2_trace_fopen("window_events.txt", "w");
		}
		if (file == nullptr) {
			enabled = 0;
			return;
		}
	}
	std::fprintf(file, "[F%llu] ", sea2_hd_frame_index);
	va_list args;
	va_start(args, fmt);
	std::vfprintf(file, fmt, args);
	va_end(args);
	std::fputc('\n', file);
	// 逐行 fflush 在建筑内每帧几十条日志时会明显拖慢帧率；改为批量刷盘，
	// 正常退出或缓冲满时才落盘。崩溃最多丢失最后几十行。
	static int pending = 0;
	if (++pending >= 64) {
		pending = 0;
		std::fflush(file);
	}
}

// ============================================================================
// 模块 1 · 入口、钩子与场景门控
// 游戏入口签名匹配、场景探测门控、资源路径解析、立绘框位置定义。
// ============================================================================
#pragma region Module 1 - Entry, hooks, scene gating
namespace {

constexpr uint16_t Kao64Entry = 0x7cdd;
constexpr uint16_t Kao48Entry = 0x7d4c;
constexpr size_t SignatureSize = 32;
constexpr int MaxTraceEvents = 256;

constexpr int HdScale = 4;
constexpr int VgaWidth = 640;
constexpr int VgaHeight = 480;
constexpr int ContentYOffset = 40;
constexpr int Kao64Width = 64;
constexpr int Kao64Height = 80;
constexpr int Kao64EntryCount = 256;
constexpr size_t MaxDrawCommands = 32;

// A box is compared as "is this pixel equal to its right/below neighbour".
// The same artwork always produces the same pattern, while a different
// picture, a cleared box or a repainted background breaks it at once. This is
// what makes the test safe to run on every frame.
constexpr int KaoRightPairs    = (Kao64Width - 1) * Kao64Height;
constexpr int KaoDownPairs     = Kao64Width * (Kao64Height - 1);
constexpr int KaoRelationBits  = KaoRightPairs + KaoDownPairs;
constexpr int KaoRelationBytes = (KaoRelationBits + 7) / 8;

// A box that still holds plain background has almost no structure, and it must
// never become the reference.
constexpr int KaoMinRelationStructure = (KaoRelationBits * 1) / 100;

// A blink or a small portrait animation moves a couple of dozen pixels. New
// artwork, a cleared box or a different scene move far more than this.
constexpr int KaoRelationTolerance = (KaoRelationBits * 10) / 100;

// The reference can only be taken once the box holds the very same picture a
// few frames in a row, so a half drawn portrait, the pointer or a dialog that
// is still appearing is never frozen.
constexpr uint8_t KaoLockStableFrames = 3;

// A portrait that the game draws into a window is complete in the single blit
// that creates the box, so waiting for its pattern to repeat only leaves the low
// resolution face on screen for a moment. A box that plainly holds a finished
// portrait is therefore drawn right away; the reference is still taken by the
// locking rule, from a picture that really repeats.
constexpr int KaoDialogPreviewMinStructure = (KaoRelationBits * 10) / 100;

// The game fades its own screen in by writing progressively brighter pixels
// into a true-colour framebuffer, so a box can be locked half way through a
// fade. Dimming collapses neighbouring colours into equality, so the finished
// picture is always the *densest* pattern: a fade only ever adds detail, while a
// cleared box, a covered box or a menu redraw is sparser or unrelated. Only a
// denser pattern may replace the reference; that keeps the portrait on screen
// during a fade without ever painting it over other artwork.
constexpr uint8_t KaoMaxReferenceUpdates = 250;

// A window, a text label, the mouse pointer or a redrawn background puts pixels
// inside the box that are not the portrait, while a fade only rescales them.
// The box is therefore also compared pixel by pixel, after the brightness has
// been normalised away. Only those pixels keep the game's own artwork, so a
// pointer passing over a face no longer switches the whole box back to the low
// resolution picture.
constexpr int KaoForeignPixelTolerance = 36;

// 指针盖在立绘上时，像素与锁存时的立绘像素差得这么多，就是箭头本体。
// 立绘是逐帧不变的静态画面，只有指针会把它改写，所以门槛接近"只要有差别"。
constexpr int KaoPointerStoredTolerance = 24;

// The brightness is fitted on the pixels that already agree with the fit. A
// window or a dialog inside the box is not part of that fit, so it can no
// longer drag the gain and the offset away from the portrait and turn a large
// part of an intact face into false "foreign" pixels.
constexpr int KaoFitInlierTolerance = KaoForeignPixelTolerance * 3;
constexpr int KaoMinFitInlierRatio  = 20;

// Only a box that holds nothing but the picture may refresh the stored pixels.
constexpr int KaoMaxForeignPixels = 40;

// Below this many matching pixels the box no longer shows the portrait at all,
// and drawing there would leave a piece of artwork behind on another screen.
// A dialog, a label or a window is drawn as a block, so the pixels that do not
// belong to the picture form long runs inside a row. Such a block may cover a
// large part of the box and the rest still shows the portrait; a different
// picture scatters its mismatches all over the box instead.
constexpr int KaoOverlayRunRatio = 70;

constexpr int KaoMinOverlayMatchingPixels = (Kao64Width * Kao64Height * 25) / 100;
constexpr int KaoMinCleanMatchingPixels   = (Kao64Width * Kao64Height * 90) / 100;

// A face that is not covered at all still differs in a handful of pixels after
// the brightness was fitted away, a fade even more, so a few foreign pixels are
// always tolerated.
constexpr int KaoMinFittedMatchingPixels = (Kao64Width * Kao64Height * 70) / 100;

// A window, a dialog and its "yes/no" buttons are flat panels far wider than a
// portrait box, so their paper continues past the left or the right edge of the
// box, while a colour of the portrait itself never leaves it. The paper can be
// almost the same colour as the picture underneath, and then the pixel test
// above cannot tell it apart and the artwork is painted over the panel exactly
// where that happens. Every stretch of one colour that leaves the box like that
// is therefore handed back to the game as a whole.
constexpr int KaoPanelProbe = 32;
constexpr int KaoPanelReach = 16;

// The "yes/no" confirmation box is small enough to stay inside a portrait box,
// so the test above never sees it. It is a panel all the same: long stretches of
// one single colour, painted over a picture that has texture in those very
// pixels. A flat stretch of the portrait itself always carries the same colour
// in the stored pixels, so the two can be told apart without knowing where the
// game put the box - which follows the pointer, but never by a distance that is
// known in advance.
constexpr int KaoFlatPanelRun      = 8;
constexpr int KaoFlatPanelMinArea  = 64;

// A stored pixel reference can be taken while the screen is still fading, and
// then it never matches again. Only a box whose pattern is still practically
// the stored one may take a new reference: a dialog, a label or another scene
// changes the pattern far more than this.
constexpr int KaoStaleReferenceTolerance = (KaoRelationBits * 2) / 100;
constexpr uint8_t KaoMaxRelocks          = 8;

// A box that never repeats itself cannot be verified frame by frame. After
// this many frames without a stable picture it is drawn unconditionally again,
// which is exactly how it behaved before per-frame verification existed. The
// delay is long on purpose: an unconditional draw over other artwork is worse
// than leaving the box untouched.
constexpr uint16_t KaoSettleGiveUpFrames = 600;

// The segment word of the far call at bytes 20-21 is relocated at load time.
constexpr std::array<uint8_t, SignatureSize> Kao64Signature = {
        0x55, 0x8b, 0xec, 0x81, 0xec, 0x00, 0x01, 0x53,
        0x52, 0x50, 0xa1, 0xda, 0x03, 0x8d, 0x9e, 0x00,
        0xff, 0x9a, 0x0e, 0x75, 0x00, 0x00, 0xb8, 0x80,
        0x07, 0x50, 0xff, 0xb6, 0xfe, 0xfe, 0x8d, 0x86,
};

constexpr std::array<uint8_t, SignatureSize> Kao48Signature = {
        0x55, 0x8b, 0xec, 0x81, 0xec, 0x00, 0x01, 0x53,
        0x52, 0x50, 0xa1, 0xda, 0x03, 0x8d, 0x9e, 0x00,
        0xff, 0x9a, 0x0e, 0x75, 0x00, 0x00, 0x2b, 0xc0,
        0x50, 0x8b, 0x8e, 0xfe, 0xfe, 0x81, 0xc1, 0x80,
};

enum class AssetState { Unloaded, Loaded, Missing };

struct Asset {
	AssetState state = AssetState::Unloaded;
	std::vector<uint8_t> rgba = {};
};

struct DrawCommand {
	uint16_t entry = 0;
	uint16_t x = 0;
	uint16_t y = 0;
	// The only thing remembered about the box is the equality pattern the game
	// left there. It is rewritten only when the same picture is found brightened
	// by an unfinished fade, never when the box shows something else.
	bool locked         = false;
	bool reported       = false;
	bool matched_last   = true;
	bool masked_last    = false;
	// Set by the composite loop on the frames this command's portrait is
	// really painted. window_restore_pixels() must not keep a portrait (or the
	// HD background behind it) on frames where the portrait layer skipped the
	// box, or a window drawn over it would be pierced.
	bool painted_last   = false;
	uint8_t stable      = 0;
	uint8_t updates     = 0;
	uint16_t unsettled  = 0;
	std::array<uint8_t, KaoRelationBytes> reference = {};
	// The very pixels of the box as they were when the portrait was last seen
	// untouched, used to notice a window, a label or the pointer drawn on top.
	bool pixels_valid = false;
	std::array<uint32_t, Kao64Width * Kao64Height> pixels = {};
	// One flag per source pixel: set when the box holds something else at that
	// spot. Only the flagged 4x4 blocks keep the game's own artwork.
	std::array<uint8_t, Kao64Width * Kao64Height> covered = {};
	// Set when the foreign pixels of this frame form a solid block (a dialog, a
	// label, a window) instead of being scattered over the picture (a different
	// portrait or another scene). A block may hide a large part of the box and
	// the rest still shows the portrait, so less of it has to match.
	bool overlay_like = false;
	// How the stored picture maps onto the box this frame: current = gain *
	// stored + offset, per channel (B, G, R). A screen fade is exactly such a
	// transform, so the artwork is dimmed with the very same numbers instead of
	// staying lit while the rest of the screen goes dark.
	std::array<float, 3> fade_gain   = {1.0f, 1.0f, 1.0f};
	std::array<float, 3> fade_offset = {0.0f, 0.0f, 0.0f};
	// A reference that was taken while the screen was still fading can become
	// unusable. Taking a new one is allowed, but only a few times: a box that
	// keeps failing must not repaint itself back and forth.
	uint8_t relocks = 0;
};

// The character selection screen is the only screen that shows several
// portraits at once. The game always draws them at these six places, and while
// the screen is up the picture inside a box cannot become another picture, so
// these boxes are followed by a rule of their own instead of the generic
// per-frame verification below.
//
// The screen is recognised by its content, not by the commands: the commands
// stay in the list for the rest of the session, so counting them would keep the
// screen "active" long after it is gone and paint portraits over the next one.
// A screen fade only rescales the brightness, which leaves the equality pattern
// of a portrait almost untouched, so a box that still shows its picture differs
// in a couple of pairs while another screen - flat map water, a harbour, a menu
// - changes far more of them. The box is compared against the frozen pattern
// with a generous allowance, because a dialog or the pointer may slice through
// a picture without replacing the screen.
constexpr int KaoSceneIntactTolerance = (KaoRelationBits * 50) / 100;
constexpr int KaoSceneMinIntactBoxes  = 4;

// The six places hold a portrait on the character selection screen and nothing
// else in the whole game, so the commands of that screen are removed once it is
// gone instead of being followed for the rest of the session. Two independent
// signs say it is gone: the game paints every screen change from or to black,
// and the six portraits together are dense with edges, so a map, a harbour or a
// menu leaves the boxes far flatter than the frozen picture.
constexpr int KaoBlackScreenLuma       = 10;
constexpr int KaoLitScreenLuma         = 20;
constexpr int KaoSceneMinDetailedBoxes = 2;
constexpr int KaoSceneRetireFrames     = 90;

constexpr std::array<std::pair<uint16_t, uint16_t>, 6> ScenePortraitBoxes = {
        {
                {512, 168},
                {328, 256},
                {280, 80},
                {184, 56},
                {104, 280},
                {56, 184},
        },
};

// 头像装饰框相对头像实际向外扩的像素：右、下是投影阴影，比左、上多。
constexpr int PortraitFrameLeft   = 8;
constexpr int PortraitFrameTop    = 6;
constexpr int PortraitFrameRight  = 8;
constexpr int PortraitFrameBottom = 11;

bool is_scene_portrait_box(const DrawCommand& command)
{
	for (const auto& box : ScenePortraitBoxes) {
		if (command.x == box.first && command.y == box.second) {
			return true;
		}
	}
	return false;
}

// 角色选择界面的每个头像外面还有一圈装饰边框，右侧和底侧再带一条阴影。
// 游戏在悬停 / 点击头像时会把这一圈边框重新画一遍，VGA 写追踪于是把
// "头像 + 边框"当成一扇 80x97 的窗口登记下来；随后的窗口恢复又把高清
// 底图上这圈边框改回 4 倍原始像素，高清头像外围就多出一圈低清。
// 这圈边框本来就是底图（graph2）的一部分，不是盖在底图上的窗口，应当
// 按底图照常高清，绝不能登记成窗口。
bool rect_is_portrait_frame(const int x, const int y, const int width,
                            const int height)
{
	// 实测外扩：左 8、上 6、右 8、下 11（含阴影），这里留一点余量。
	constexpr int PortraitFrameMaxMargin = 16;
	for (const auto& box : ScenePortraitBoxes) {
		const int left   = box.first - x;
		const int top    = box.second + ContentYOffset - y;
		const int right  = x + width - (box.first + Kao64Width);
		const int bottom = y + height -
		                   (box.second + ContentYOffset + Kao64Height);
		if (left < 0 || top < 0 || right < 0 || bottom < 0) {
			continue;
		}
		if (left <= PortraitFrameMaxMargin && top <= PortraitFrameMaxMargin &&
		    right <= PortraitFrameMaxMargin &&
		    bottom <= PortraitFrameMaxMargin) {
			return true;
		}
	}
	return false;
}

// Text glyphs are 16x14 cells drawn by the same planar blitter. HD replaces
// them with 4x simplified glyphs from a baked atlas.
constexpr int TextGlyphWidth  = 16;
constexpr int TextGlyphHeight = 14;
constexpr int TextGlyphBytes  = 28;
constexpr uint16_t StagingGlyphOffset = 0xf812;
constexpr size_t MaxTextCells = 1200;

// A cell the pointer does not hide and that still cannot be read has lost the
// glyph it was registered for: the screen it belonged to is gone. Such a record
// must not stay drawable, or the pointer would paint the characters of the
// previous screen back on top of the one that replaced it.
constexpr uint8_t TextCellMissLimit = 3;

using GlyphMask = std::array<uint8_t, TextGlyphBytes>;

// The text state is where the game drew a glyph plus the glyph itself. Every
// frame still identifies the cell again from the framebuffer, which is what
// follows a highlight colour change or a menu re-draw. The remembered glyph is
// only used when the pointer sits on the cell and its own pixels are no longer
// enough to name the character: the blit that drew it still names it.
struct TextCell {
	uint16_t x = 0;
	uint16_t y = 0;
	bool known  = false;
	uint16_t record = 0;
	GlyphMask mask = {};
	// Filled in every frame by the first pass: whether the cell could be read
	// on its own and the colours the text on screen is made of. A cell the
	// pointer hides borrows both from the rest of its line.
	bool seen_this_frame = false;
	uint32_t ink         = 0;
	uint32_t background  = 0;
	// 以下三项只在 `seen_this_frame` 为真的那一帧有意义（每帧开头都会清掉），
	// 因此它们永远是“当前画面”的证据，不会把别的页面上的旧字带出来。
	// `screen_ink` 是笔画在屏幕上的真实颜色：普通字就等于 `ink`，网点字
	// （不可用菜单项）的 `ink` 是用于显示的 50% 灰，两者不同。
	uint32_t screen_ink  = 0;
	bool stipple         = false;
	uint8_t stipple_phase = 0;
	// 本帧允许被高清瓦片覆盖的行（14 位）。只有像素完全干净的行才置位，
	// 被对话框、按钮、指针压住的行一律为 0，那些像素保持游戏原本的内容，
	// 因此面板永远在字上面。只在 `seen_this_frame` 为真的那一帧有意义。
	uint16_t row_mask = 0;
	// Set as soon as the cell could be read on its own on the screen that is up
	// now, and cleared for every cell that a screen change left behind. A record
	// that was never verified on this screen is never painted below the pointer,
	// which is what keeps the characters of the previous screen from returning.
	bool verified        = false;
	bool seen_last_frame = false;
	// Frames in a row in which the cell could not be read although the pointer
	// was nowhere near it. Reaching the limit drops the record for good.
	uint8_t misses       = 0;
	// 本帧被指针完全盖住、没有任何像素可核对，但此前已在当前画面认出过。
	// 绘制阶段若发现同行的邻居这一帧仍被认出，就照记下的字形与颜色整格
	// 画高清；否则宁可不画，也不把旧画面的字带到新画面上。
	bool pointer_hidden = false;
	// 这一格被字库 blit 写下时的 blit_order。遮挡判定只把比它更晚画出的
	// 登记矩形/窗口当成遮挡物，更早画出的东西压不住它。
	uint32_t order = 0;
	// 本帧部分遮挡识别里弃权像素是否来自登记过的遮挡矩形。绘制端靠它把
	// 这些矩形内的源像素整块贴回，遮挡物永远压在最上层。
	bool rect_covered = false;
	// 临时取证字段（查完"标点先于文字显示"后与对应日志一起删除）：
	// 本帧识别通道 / 失败码，与上一帧的对应值，用来在资料框带内逐格
	// 记录状态变化。通道：0=失败 1=精确 2=网点 3=指针 4=部分遮挡。
	int trace_path      = 0;
	int trace_fail      = 0;
	int trace_prev_path = -1;
	int trace_prev_fail = 0;
};

// Plain text holds three distinct colours: the ink plus up to two shades of a
// dithered background. A hovered or selected entry is redrawn on a highlight
// bar and may carry a cursor or a border as well, so the cell is allowed a few
// more. The glyph itself must still be one single colour whose 224-bit pattern
// indexes exactly one font record, which is what keeps the test safe on
// pictures that are not text at all.
constexpr int MinGlyphInkPixels = 4;
constexpr int MaxGlyphInkPixels = 150;
constexpr int MaxTextCellColors = 6;

// The pointer is a thin outline arrow of roughly 16x24 pixels whose hotspot is
// the reported position, so its body reaches that far to the right and below
// (and a little up and left when the hotspot is not at the very corner). A cell
// is treated as hovered whenever any of that body can reach it.
constexpr int TextPointerMargin = 24;

// The 4-direction navigation cursor on the port map is wider than the plain
// arrow, so the box has to be generous enough to catch every cell the player
// can point at. 40x40 is comfortably larger than the full four-arrow sprite
// while still staying far smaller than the text-cell "near the pointer" margin.
constexpr int PointerBoxSlack  = 6;
constexpr int PointerBoxWidth  = 36;
constexpr int PointerBoxHeight = 40;
// 上面那个 40x40 的框是给"跳过指针附近的字形/边框采样"用的，范围必须宽。
// 叠加绘制不能沿用它：源里的箭头本体只有 16x16，多留 2 像素余量就够，
// 否则箭头周围一大片低清像素会被 4 倍贴回去，形成块状残像。
constexpr int PointerDrawSlack  = 2;
constexpr int PointerDrawWidth  = 20;
constexpr int PointerDrawHeight = 20;
// 只有和参考图差得很远的像素才可能是箭头描边。颜色抖动、字体边缘这种
// 小差异也贴成 4 倍的话，同样会留下一圈残像。
constexpr int PointerDrawTolerance = 120;

constexpr int GlyphAtlasColumns = 64;
constexpr int GlyphTileWidth    = TextGlyphWidth * HdScale;
constexpr int GlyphTileHeight   = TextGlyphHeight * HdScale;

// The numerals and ASCII punctuation/letters are not text cells: the
// renderer fetches an 8x8 glyph from the VGA BIOS font (F000:FA6E), expands
// every row twice and blits an 8x16 cell with width 1. The 8x8 source
// shapes are fixed, so a cell can be named by matching that bitmap. Their
// 4x tiles share simplified_atlas.png.
constexpr int AsciiGlyphWidth      = 8;
constexpr int AsciiGlyphHeight     = 16;
constexpr int AsciiGlyphBytes      = 16;
constexpr size_t MaxAsciiCells     = 600;
constexpr int DigitAtlasTileWidth  = AsciiGlyphWidth * HdScale;
constexpr int DigitAtlasTileHeight = 14 * HdScale;

// Tile layout inside simplified_atlas.png (64x56 tiles, 64 columns):
//   Han            : 0 .. 5400                    (5401 tiles, records 684..6084)
//   Digits         : 5401 .. 5410                 (10 tiles, 0-9)
//   Extra glyphs   : 5411 .. 5439                 (29 reserved tiles)
//   Symbols        : 5440 .. 5847                 (408 tiles, 1.PAT records 0..407)
//   ASCII          : 5848 .. 5942                 (95 tiles, 0x20..0x7E)
constexpr int SymbolFirstRecord   = 0;
constexpr int SymbolRecordCount   = 408;
constexpr int ExtraGlyphFirstAtlasTile = sea2_glyph_map::RecordCount + 10; // 5411..5439
constexpr int SymbolFirstAtlasTile = sea2_glyph_map::RecordCount + 39; // 5440
constexpr int AsciiFirstAtlasTile  = SymbolFirstAtlasTile + SymbolRecordCount;
constexpr int AsciiTileFor         = 0x20;     // ASCII tile 0 corresponds to code 0x20 (' ')
constexpr int AsciiPrintableCount  = 95;        // 0x20..0x7E
// Number of tiles baked into simplified_atlas.png.
constexpr int TotalAtlasTiles      = AsciiFirstAtlasTile + AsciiPrintableCount;

// The name entry screen draws from a second font file, 2.PAT. It stores glyphs
// in exactly the same 512-byte sectors (18 glyphs of 28 bytes plus 8 bytes of
// padding) but holds a different set of characters, so a record number means
// something else there and the content of 1.PAT never matches. Its glyphs are
// indexed by their bitmap as well and get their own block of tiles after the
// baked atlas; those tiles are produced from the bitmaps at load time.
constexpr int Font2RecordCount     = 7650; // 425 sectors x 18 glyphs
constexpr uint16_t Font2RecordBase = 0x8000;
constexpr int Font2FirstAtlasTile =
        (TotalAtlasTiles + GlyphAtlasColumns - 1) / GlyphAtlasColumns *
        GlyphAtlasColumns;
constexpr int AllAtlasTiles        = Font2FirstAtlasTile + Font2RecordCount;

// Simplified characters that Big5 does not contain, such as 着, have no 1.PAT
// record of their own. Their 4x glyphs live in the reserved tiles after the
// digits and are addressed with a synthetic record number; draw_text_cell only
// converts the number back to a tile index, so any number works.
struct ExtraGlyph {
	uint32_t simplified;
	int atlas_tile;
};
constexpr std::array<ExtraGlyph, 1> ExtraGlyphs = {{
	{0x7740, ExtraGlyphFirstAtlasTile}, // 着
}};

// The first 128 characters of int10_font_08 (F000:FA6E). 0x30..0x39 are the
// digits, 0x41..0x5A uppercase, 0x61..0x7A lowercase, and 0x21..0x2F/0x3A..0x40/
// 0x5B..0x60/0x7B..0x7E punctuation. The renderer duplicates each row when it
// blits them, so an ASCII cell bitmap is 8x16 with every byte repeated.
constexpr uint8_t AsciiFont8x8[128][8] = {
	{0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
	{0x7e, 0x81, 0xa5, 0x81, 0xbd, 0x99, 0x81, 0x7e},
	{0x7e, 0xff, 0xdb, 0xff, 0xc3, 0xe7, 0xff, 0x7e},
	{0x6c, 0xfe, 0xfe, 0xfe, 0x7c, 0x38, 0x10, 0x00},
	{0x10, 0x38, 0x7c, 0xfe, 0x7c, 0x38, 0x10, 0x00},
	{0x38, 0x7c, 0x38, 0xfe, 0xfe, 0x7c, 0x38, 0x7c},
	{0x10, 0x10, 0x38, 0x7c, 0xfe, 0x7c, 0x38, 0x7c},
	{0x00, 0x00, 0x18, 0x3c, 0x3c, 0x18, 0x00, 0x00},
	{0xff, 0xff, 0xe7, 0xc3, 0xc3, 0xe7, 0xff, 0xff},
	{0x00, 0x3c, 0x66, 0x42, 0x42, 0x66, 0x3c, 0x00},
	{0xff, 0xc3, 0x99, 0xbd, 0xbd, 0x99, 0xc3, 0xff},
	{0x0f, 0x07, 0x0f, 0x7d, 0xcc, 0xcc, 0xcc, 0x78},
	{0x3c, 0x66, 0x66, 0x66, 0x3c, 0x18, 0x7e, 0x18},
	{0x3f, 0x33, 0x3f, 0x30, 0x30, 0x70, 0xf0, 0xe0},
	{0x7f, 0x63, 0x7f, 0x63, 0x63, 0x67, 0xe6, 0xc0},
	{0x99, 0x5a, 0x3c, 0xe7, 0xe7, 0x3c, 0x5a, 0x99},
	{0x80, 0xe0, 0xf8, 0xfe, 0xf8, 0xe0, 0x80, 0x00},
	{0x02, 0x0e, 0x3e, 0xfe, 0x3e, 0x0e, 0x02, 0x00},
	{0x18, 0x3c, 0x7e, 0x18, 0x18, 0x7e, 0x3c, 0x18},
	{0x66, 0x66, 0x66, 0x66, 0x66, 0x00, 0x66, 0x00},
	{0x7f, 0xdb, 0xdb, 0x7b, 0x1b, 0x1b, 0x1b, 0x00},
	{0x3e, 0x63, 0x38, 0x6c, 0x6c, 0x38, 0xcc, 0x78},
	{0x00, 0x00, 0x00, 0x00, 0x7e, 0x7e, 0x7e, 0x00},
	{0x18, 0x3c, 0x7e, 0x18, 0x7e, 0x3c, 0x18, 0xff},
	{0x18, 0x3c, 0x7e, 0x18, 0x18, 0x18, 0x18, 0x00},
	{0x18, 0x18, 0x18, 0x18, 0x7e, 0x3c, 0x18, 0x00},
	{0x00, 0x18, 0x0c, 0xfe, 0x0c, 0x18, 0x00, 0x00},
	{0x00, 0x30, 0x60, 0xfe, 0x60, 0x30, 0x00, 0x00},
	{0x00, 0x00, 0xc0, 0xc0, 0xc0, 0xfe, 0x00, 0x00},
	{0x00, 0x24, 0x66, 0xff, 0x66, 0x24, 0x00, 0x00},
	{0x00, 0x18, 0x3c, 0x7e, 0xff, 0xff, 0x00, 0x00},
	{0x00, 0xff, 0xff, 0x7e, 0x3c, 0x18, 0x00, 0x00},
	{0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
	{0x30, 0x78, 0x78, 0x30, 0x30, 0x00, 0x30, 0x00},
	{0x6c, 0x6c, 0x6c, 0x00, 0x00, 0x00, 0x00, 0x00},
	{0x6c, 0x6c, 0xfe, 0x6c, 0xfe, 0x6c, 0x6c, 0x00},
	{0x30, 0x7c, 0xc0, 0x78, 0x0c, 0xf8, 0x30, 0x00},
	{0x00, 0xc6, 0xcc, 0x18, 0x30, 0x66, 0xc6, 0x00},
	{0x38, 0x6c, 0x38, 0x76, 0xdc, 0xcc, 0x76, 0x00},
	{0x60, 0x60, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00},
	{0x18, 0x30, 0x60, 0x60, 0x60, 0x30, 0x18, 0x00},
	{0x60, 0x30, 0x18, 0x18, 0x18, 0x30, 0x60, 0x00},
	{0x00, 0x66, 0x3c, 0xff, 0x3c, 0x66, 0x00, 0x00},
	{0x00, 0x30, 0x30, 0xfc, 0x30, 0x30, 0x00, 0x00},
	{0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x30, 0x60},
	{0x00, 0x00, 0x00, 0xfc, 0x00, 0x00, 0x00, 0x00},
	{0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x30, 0x00},
	{0x06, 0x0c, 0x18, 0x30, 0x60, 0xc0, 0x80, 0x00},
	{0x7c, 0xc6, 0xce, 0xde, 0xf6, 0xe6, 0x7c, 0x00},
	{0x30, 0x70, 0x30, 0x30, 0x30, 0x30, 0xfc, 0x00},
	{0x78, 0xcc, 0x0c, 0x38, 0x60, 0xcc, 0xfc, 0x00},
	{0x78, 0xcc, 0x0c, 0x38, 0x0c, 0xcc, 0x78, 0x00},
	{0x1c, 0x3c, 0x6c, 0xcc, 0xfe, 0x0c, 0x1e, 0x00},
	{0xfc, 0xc0, 0xf8, 0x0c, 0x0c, 0xcc, 0x78, 0x00},
	{0x38, 0x60, 0xc0, 0xf8, 0xcc, 0xcc, 0x78, 0x00},
	{0xfc, 0xcc, 0x0c, 0x18, 0x30, 0x30, 0x30, 0x00},
	{0x78, 0xcc, 0xcc, 0x78, 0xcc, 0xcc, 0x78, 0x00},
	{0x78, 0xcc, 0xcc, 0x7c, 0x0c, 0x18, 0x70, 0x00},
	{0x00, 0x30, 0x30, 0x00, 0x00, 0x30, 0x30, 0x00},
	{0x00, 0x30, 0x30, 0x00, 0x00, 0x30, 0x30, 0x60},
	{0x18, 0x30, 0x60, 0xc0, 0x60, 0x30, 0x18, 0x00},
	{0x00, 0x00, 0xfc, 0x00, 0x00, 0xfc, 0x00, 0x00},
	{0x60, 0x30, 0x18, 0x0c, 0x18, 0x30, 0x60, 0x00},
	{0x78, 0xcc, 0x0c, 0x18, 0x30, 0x00, 0x30, 0x00},
	{0x7c, 0xc6, 0xde, 0xde, 0xde, 0xc0, 0x78, 0x00},
	{0x30, 0x78, 0xcc, 0xcc, 0xfc, 0xcc, 0xcc, 0x00},
	{0xfc, 0x66, 0x66, 0x7c, 0x66, 0x66, 0xfc, 0x00},
	{0x3c, 0x66, 0xc0, 0xc0, 0xc0, 0x66, 0x3c, 0x00},
	{0xf8, 0x6c, 0x66, 0x66, 0x66, 0x6c, 0xf8, 0x00},
	{0xfe, 0x62, 0x68, 0x78, 0x68, 0x62, 0xfe, 0x00},
	{0xfe, 0x62, 0x68, 0x78, 0x68, 0x60, 0xf0, 0x00},
	{0x3c, 0x66, 0xc0, 0xc0, 0xce, 0x66, 0x3e, 0x00},
	{0xcc, 0xcc, 0xcc, 0xfc, 0xcc, 0xcc, 0xcc, 0x00},
	{0x78, 0x30, 0x30, 0x30, 0x30, 0x30, 0x78, 0x00},
	{0x1e, 0x0c, 0x0c, 0x0c, 0xcc, 0xcc, 0x78, 0x00},
	{0xe6, 0x66, 0x6c, 0x78, 0x6c, 0x66, 0xe6, 0x00},
	{0xf0, 0x60, 0x60, 0x60, 0x62, 0x66, 0xfe, 0x00},
	{0xc6, 0xee, 0xfe, 0xfe, 0xd6, 0xc6, 0xc6, 0x00},
	{0xc6, 0xe6, 0xf6, 0xde, 0xce, 0xc6, 0xc6, 0x00},
	{0x38, 0x6c, 0xc6, 0xc6, 0xc6, 0x6c, 0x38, 0x00},
	{0xfc, 0x66, 0x66, 0x7c, 0x60, 0x60, 0xf0, 0x00},
	{0x78, 0xcc, 0xcc, 0xcc, 0xdc, 0x78, 0x1c, 0x00},
	{0xfc, 0x66, 0x66, 0x7c, 0x6c, 0x66, 0xe6, 0x00},
	{0x78, 0xcc, 0xe0, 0x70, 0x1c, 0xcc, 0x78, 0x00},
	{0xfc, 0xb4, 0x30, 0x30, 0x30, 0x30, 0x78, 0x00},
	{0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xfc, 0x00},
	{0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x78, 0x30, 0x00},
	{0xc6, 0xc6, 0xc6, 0xd6, 0xfe, 0xee, 0xc6, 0x00},
	{0xc6, 0xc6, 0x6c, 0x38, 0x38, 0x6c, 0xc6, 0x00},
	{0xcc, 0xcc, 0xcc, 0x78, 0x30, 0x30, 0x78, 0x00},
	{0xfe, 0xc6, 0x8c, 0x18, 0x32, 0x66, 0xfe, 0x00},
	{0x78, 0x60, 0x60, 0x60, 0x60, 0x60, 0x78, 0x00},
	{0xc0, 0x60, 0x30, 0x18, 0x0c, 0x06, 0x02, 0x00},
	{0x78, 0x18, 0x18, 0x18, 0x18, 0x18, 0x78, 0x00},
	{0x10, 0x38, 0x6c, 0xc6, 0x00, 0x00, 0x00, 0x00},
	{0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff},
	{0x30, 0x30, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00},
	{0x00, 0x00, 0x78, 0x0c, 0x7c, 0xcc, 0x76, 0x00},
	{0xe0, 0x60, 0x60, 0x7c, 0x66, 0x66, 0xdc, 0x00},
	{0x00, 0x00, 0x78, 0xcc, 0xc0, 0xcc, 0x78, 0x00},
	{0x1c, 0x0c, 0x0c, 0x7c, 0xcc, 0xcc, 0x76, 0x00},
	{0x00, 0x00, 0x78, 0xcc, 0xfc, 0xc0, 0x78, 0x00},
	{0x38, 0x6c, 0x60, 0xf0, 0x60, 0x60, 0xf0, 0x00},
	{0x00, 0x00, 0x76, 0xcc, 0xcc, 0x7c, 0x0c, 0xf8},
	{0xe0, 0x60, 0x6c, 0x76, 0x66, 0x66, 0xe6, 0x00},
	{0x30, 0x00, 0x70, 0x30, 0x30, 0x30, 0x78, 0x00},
	{0x0c, 0x00, 0x0c, 0x0c, 0x0c, 0xcc, 0xcc, 0x78},
	{0xe0, 0x60, 0x66, 0x6c, 0x78, 0x6c, 0xe6, 0x00},
	{0x70, 0x30, 0x30, 0x30, 0x30, 0x30, 0x78, 0x00},
	{0x00, 0x00, 0xcc, 0xfe, 0xfe, 0xd6, 0xc6, 0x00},
	{0x00, 0x00, 0xf8, 0xcc, 0xcc, 0xcc, 0xcc, 0x00},
	{0x00, 0x00, 0x78, 0xcc, 0xcc, 0xcc, 0x78, 0x00},
	{0x00, 0x00, 0xdc, 0x66, 0x66, 0x7c, 0x60, 0xf0},
	{0x00, 0x00, 0x76, 0xcc, 0xcc, 0x7c, 0x0c, 0x1e},
	{0x00, 0x00, 0xdc, 0x76, 0x66, 0x60, 0xf0, 0x00},
	{0x00, 0x00, 0x7c, 0xc0, 0x78, 0x0c, 0xf8, 0x00},
	{0x10, 0x30, 0x7c, 0x30, 0x30, 0x34, 0x18, 0x00},
	{0x00, 0x00, 0xcc, 0xcc, 0xcc, 0xcc, 0x76, 0x00},
	{0x00, 0x00, 0xcc, 0xcc, 0xcc, 0x78, 0x30, 0x00},
	{0x00, 0x00, 0xc6, 0xd6, 0xfe, 0xfe, 0x6c, 0x00},
	{0x00, 0x00, 0xc6, 0x6c, 0x38, 0x6c, 0xc6, 0x00},
	{0x00, 0x00, 0xcc, 0xcc, 0xcc, 0x7c, 0x0c, 0xf8},
	{0x00, 0x00, 0xfc, 0x98, 0x30, 0x64, 0xfc, 0x00},
	{0x1c, 0x30, 0x30, 0xe0, 0x30, 0x30, 0x1c, 0x00},
	{0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x18, 0x00},
	{0xe0, 0x30, 0x30, 0x1c, 0x30, 0x30, 0xe0, 0x00},
	{0x76, 0xdc, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
	{0x00, 0x10, 0x38, 0x6c, 0xc6, 0xc6, 0xfe, 0x00},
};


// Match an 8x16 "expanded" BIOS bitmap to its 8x8 source row pattern and
// return the ASCII code (0..127). -1 means the bitmap is not in the table.
int ascii_from_bitmap(const uint8_t* bitmap)
{
	for (int code = 0; code < 128; ++code) {
		bool match = true;
		for (int row = 0; row < 8 && match; ++row) {
			const uint8_t src = AsciiFont8x8[code][row];
			if (bitmap[row * 2] != src || bitmap[row * 2 + 1] != src) {
				match = false;
			}
		}
		if (match) {
			return code;
		}
	}
	return -1;
}

// Fill `mask` with the vertically-doubled 8x16 bitmap of `code`.  Used to
// verify that a cell still shows the same glyph on every frame.
void ascii_mask(const int code, uint8_t* mask)
{
	if (code < 0 || code >= 128) {
		for (int i = 0; i < AsciiGlyphBytes; ++i) {
			mask[i] = 0;
		}
		return;
	}
	for (int row = 0; row < 8; ++row) {
		const uint8_t src = AsciiFont8x8[code][row];
		mask[row * 2]     = src;
		mask[row * 2 + 1] = src;
	}
}

// Map a 1.PAT record number to an atlas tile index, or -1 if no tile.
// Records 0..407 are the symbol block (mapped in order of Big5 A140..A3BF
// allocated code points), records 684..6084 are Han characters. Records
// 408..683 are expansion glyphs not currently replaced and return -1.
// 2.PAT records use the synthetic numbers from Font2RecordBase on and live in
// their own block at the end of the atlas.
int glyph_atlas_tile(const uint16_t record)
{
	if (record >= Font2RecordBase) {
		const int index = record - Font2RecordBase;
		return index < Font2RecordCount ? Font2FirstAtlasTile + index : -1;
	}
	if (record >= sea2_glyph_map::FirstRecord) {
		return record - sea2_glyph_map::FirstRecord;
	}
	if (record < SymbolFirstRecord + SymbolRecordCount) {
		return SymbolFirstAtlasTile + static_cast<int>(record);
	}
	return -1;
}

struct GlyphAtlas {
	AssetState state = AssetState::Unloaded;
	int width        = 0;
	int height       = 0;
	std::vector<uint8_t> alpha     = {};
	std::vector<uint8_t> available = {};
};

// An ASCII digit cell: the renderer blits a vertically doubled 8x8 BIOS glyph
// into an 8x16 rectangle. Its bitmap names the digit, so no font table of the
// game is needed; every frame still checks that the bitmap is on screen before
// the 4x tile is drawn.
struct AsciiCell {
	uint16_t x     = 0; // pixel x of the 8x16 cell
	uint16_t y     = 0; // pixel y of the 16-row cell
	uint8_t digit  = 0;
	uint8_t misses = 0;
	// 登记这一格时游戏画到第几笔。之后画的对话框、窗口次序更大，就是压在
	// 这一格上面的东西；先画的背景次序更小，永远不算遮挡。
	uint32_t order = 0;
	// The colours the cell was last read with. A pointer that covers almost the
	// whole cell leaves too little shape to name them, and the tile still has to
	// keep the ink and the paper of the line, so they are remembered until the
	// screen is replaced.
	uint32_t background  = 0;
	uint32_t ink         = 0;
	bool colors_valid    = false;
	bool seen_this_frame = false;
	// 本帧有像素压在这一格上（对话框、按钮、指针）。整格照常画高清，画完把
	// 这些像素原样贴回，压在上面的东西就永远在最上层。
	bool has_overlay = false;
	// The composite buffer persists between frames, so a cell that stops being
	// painted has to trigger a full rebuild, otherwise the last tile stays on
	// screen as a ghost number.
	bool drawn = false;
	// 游戏在这一帧刚刚把这一格的字形 blit 上来。位置、字形、时机都是它自己
	// 给的，这就是最硬的证据：即使取色被淡入或背景花纹干扰、结构校验过不了，
	// 也可以直接换高清，不必等画面稳定。按帧递减，避免一次被压住就再没有
	// 机会。
	uint8_t fresh = 0;
};

std::deque<TextCell> text_cells = {};
std::deque<AsciiCell> ascii_cells = {};
GlyphAtlas glyph_atlas = {};
uint16_t pending_glyph_record = 0;

// 对话框、窗口、面板底色这类整块美术都走同一个 blitter。每次这样的 blit 记下
// 矩形：数字格被它盖住的那部分直接保留游戏这一帧的像素，高清字形只画在没被
// 盖住的部分。
//
// blitter 只在"画"的时候触发，游戏关闭对话框时不会再有事件，所以记录必须自己
// 判断这块美术还在不在屏幕上。每个矩形在画完之后的第一帧采一份稀疏签名（固定
// 网格上的颜色），之后每帧比对：大面积对不上就说明这块区域已经被擦掉或换成了
// 别的画面，记录当场作废。没有这一条，一块早已关闭的对话框会一直留在数组里
// 冒充"还在屏幕上"，既压住新画面上的数字，也会把真正的对话框挤出数组。
constexpr int CoverSampleCols = 16;
constexpr int CoverSampleRows = 16;
constexpr int CoverSampleCount = CoverSampleCols * CoverSampleRows;
// 采样点变了多少比例就认定这块美术已经不在屏幕上。局部覆盖（指针、小窗口、
// 另一个对话框压住一角）远达不到一半，整块擦除或整块替换则立刻超过。
constexpr int CoverSampleMismatchPercent = 50;

struct CoverRect {
	int x          = 0;
	int y          = 0;
	int width      = 0;
	int height     = 0;
	uint32_t order = 0;
	// 画完之后第一次合成时采到的样子。blitter 钩子在画之前运行，那一刻帧缓冲
	// 里还是旧画面，所以签名只能留到这一帧的合成时补采。
	bool signature_valid = false;
	std::array<uint32_t, CoverSampleCount> signature = {};
};

// 一屏上的窗口数量有限；签名验证会先把真正消失的矩形清掉，数组只有在屏幕上
// 确实同时存在这么多块美术时才会满。
constexpr size_t MaxCoverRects = 24;
// 一本字形是 16x14（224 像素）、一个数字是 8x16（128 像素），都远小于这个门
// 槛；窗口底色、边框、整块图标才会被记下来。
constexpr int CoverMinPixels   = 512;
constexpr int CoverMinSide     = 8;
constexpr int CoverMinLongSide = 16;

std::array<CoverRect, MaxCoverRects> cover_rects = {};
size_t cover_rect_count = 0;
uint32_t blit_order     = 0;

// GRAPH 管线（计算器这类整块位图窗口）在场景资源重载时要一起清掉。
void reset_graph_arts();
// YESNO 管线（是/否选择框）同样在资源重载时清掉。
void reset_yesno_art();

void cover_rect_sample_point(const CoverRect& rect, const int index, int& x,
                             int& y)
{
	const int col = index % CoverSampleCols;
	const int row = index / CoverSampleCols;
	x = rect.x + ((rect.width - 1) * col) / (CoverSampleCols - 1);
	y = rect.y + ((rect.height - 1) * row) / (CoverSampleRows - 1);
}

void record_cover_rect(const uint16_t x, const uint16_t y,
                       const uint16_t width, const uint16_t height)
{
	// blitter 的 x 以 8 像素为单位，y 和两个尺寸以像素为单位。
	const int px = static_cast<int>(x) * 8;
	const int py = static_cast<int>(y);
	const int pw = static_cast<int>(width) * 8;
	const int ph = static_cast<int>(height);
	if (pw < CoverMinLongSide || ph < CoverMinSide ||
	    pw * ph < CoverMinPixels) {
		return;
	}
	if (px >= VgaWidth || py >= VgaHeight) {
		return;
	}
	CoverRect rect = {};
	rect.x         = px;
	rect.y         = py;
	rect.width     = std::min(pw, VgaWidth - px);
	rect.height    = std::min(ph, VgaHeight - py);
	rect.order     = blit_order;
	// 同一块美术被重画时沿用原来的记录，重新采一次签名即可。每帧都堆一份新
	// 的会把数组填满同一块对话框，真正需要的那份反而被挤掉。
	for (size_t i = 0; i < cover_rect_count; ++i) {
		auto& existing = cover_rects[i];
		if (existing.x == rect.x && existing.y == rect.y &&
		    existing.width == rect.width && existing.height == rect.height) {
			existing.order           = rect.order;
			existing.signature_valid = false;
			return;
		}
	}
	if (cover_rect_count < MaxCoverRects) {
		cover_rects[cover_rect_count++] = rect;
	} else {
		// 数组满：丢掉次序最老的一块。真正消失的矩形已经被签名验证清掉了，
		// 还能走到这里说明屏幕上确实同时有这么多块美术。
		size_t oldest = 0;
		for (size_t i = 1; i < cover_rect_count; ++i) {
			if (cover_rects[i].order < cover_rects[oldest].order) {
				oldest = i;
			}
		}
		cover_rects[oldest] = rect;
	}
}

// 每帧合成时调用一次：还没采签名的矩形补采，已有的核对，整块已经不在屏幕上
// 的矩形直接丢弃。丢弃之后，被它压住的数字立刻回到高清。
void verify_cover_rects(const uint32_t* source, const int source_width,
                        const int source_height)
{
	if (cover_rect_count == 0) {
		return;
	}
	size_t kept = 0;
	for (size_t i = 0; i < cover_rect_count; ++i) {
		CoverRect& rect = cover_rects[i];
		int mismatched  = 0;
		for (int s = 0; s < CoverSampleCount; ++s) {
			int sx = 0;
			int sy = 0;
			cover_rect_sample_point(rect, s, sx, sy);
			sx = std::clamp(sx, 0, source_width - 1);
			sy = std::clamp(sy, 0, source_height - 1);
			const auto color =
			        source[static_cast<size_t>(sy) * source_width + sx] &
			        0x00ffffffu;
			if (!rect.signature_valid) {
				rect.signature[s] = color;
			} else if (color != rect.signature[s]) {
				++mismatched;
			}
		}
		if (!rect.signature_valid) {
			rect.signature_valid = true;
		} else if (mismatched * 100 >
		           CoverSampleCount * CoverSampleMismatchPercent) {
			// 这块美术已经不在屏幕上了，记录作废。
			continue;
		}
		cover_rects[kept++] = rect;
	}
	cover_rect_count = kept;
}

// 同一个笔画、同一张纸在淡入没走完、昼夜切换或抖动之后不再是同一个数值，
// 比较颜色时留一点余量。否则整段淡入都会被判成“画已经换成别的了”。
bool colour_close(const uint32_t a, const uint32_t b)
{
	constexpr int Tolerance = 8;
	for (auto channel = 0; channel < 3; ++channel) {
		const auto shift = channel * 8;
		const auto x     = static_cast<int>((a >> shift) & 0xff);
		const auto y     = static_cast<int>((b >> shift) & 0xff);
		if (std::abs(x - y) > Tolerance) {
			return false;
		}
	}
	return true;
}

// 这一格里被别的东西真正盖住的像素，判定只看颜色：数字露在外面的部分永远是
// 自己的笔画色或纸色，被对话框、按钮、指针盖住的部分则一定不是这两种颜色。
// 这样压在上面的东西不必先被登记成"整块美术"（游戏用 8×16 细条 blit 拼界面，
// 那种矩形永远不会出现），只画露出来的部分、被盖住的整块原样贴回。
//
// 异色像素按指针框分成两堆交回给调用方：指针本体从热点向右下延伸，到不了框
// 外，所以框外的异色像素一定是别的元素（对话框、按钮、窗口）画的，框内的才
// 可能来自指针。这是唯一能把"指针盖住"和"别的东西盖住"分开的判据 —— 指针的
// 描边和实心箭尾用的就是面板墨色、纸色那几个值，只看颜色永远分不出来。
// 返回 true 表示整格 128 个像素全被异色像素盖住。
// 临时取证（查"读档界面数字掉低清"后删除）：ASCII 数字格为什么没有画高清。
// 每个失败原因每帧最多记 20 条、全程最多 800 条，避免拖慢帧率、写爆日志。
void ascii_skip_trace(const int x, const int y, const int digit,
                      const int reason, const int open_ink,
                      const int open_paper, const bool covered,
                      const bool fully_covered)
{
	static unsigned long long frame = ~0ull;
	static int in_frame              = 0;
	static int total                 = 0;
	if (sea2_hd_frame_index != frame) {
		frame    = sea2_hd_frame_index;
		in_frame = 0;
	}
	if (in_frame >= 20 || total >= 800) {
		return;
	}
	++in_frame;
	++total;
	sea2_trace_event("ASCIISKIP x=%d y=%d digit=%d reason=%d ink=%d paper=%d"
	                 " covered=%d fully=%d",
	                 x, y, digit, reason, open_ink, open_paper,
	                 covered ? 1 : 0, fully_covered ? 1 : 0);
}

bool ascii_cell_cover_mask(const uint32_t* source, const int source_width,
                           const AsciiCell& cell, const bool have_pointer,
                           const int pointer_x, const int pointer_y,
                           std::array<uint8_t, AsciiGlyphHeight>& keep,
                           int& foreign_in_box, int& foreign_out_box)
{
	keep.fill(0);
	foreign_in_box  = 0;
	foreign_out_box = 0;
	if (cell.ink == cell.background) {
		return false;
	}
	uint8_t glyph[AsciiGlyphBytes] = {};
	ascii_mask(static_cast<int>(cell.digit), glyph);
	const int box_left  = pointer_x - PointerBoxSlack;
	const int box_top   = pointer_y - PointerBoxSlack;
	const int cell_left = static_cast<int>(cell.x);
	const int cell_top  = static_cast<int>(cell.y) + ContentYOffset;
	const auto* top =
	        source + static_cast<size_t>(cell_top) * source_width + cell_left;
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const uint8_t bits = glyph[row];
		const auto* line   = top + static_cast<size_t>(row) * source_width;
		const int y_fb     = cell_top + row;
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			const bool on_glyph = (bits & (0x80u >> col)) != 0;
			// 这里必须严格相等：只要有一点余量，压在数字上的对话框、
			// 按钮就会被当成"自己的像素"，高清数字会穿透到它上面。
			if (line[col] == (on_glyph ? cell.ink : cell.background)) {
				continue;
			}
			keep[row] = static_cast<uint8_t>(keep[row] | (0x80u >> col));
			const int x_fb = cell_left + col;
			if (have_pointer && x_fb >= box_left &&
			    x_fb < box_left + PointerBoxWidth && y_fb >= box_top &&
			    y_fb < box_top + PointerBoxHeight) {
				++foreign_in_box;
			} else {
				++foreign_out_box;
			}
		}
	}
	return foreign_in_box + foreign_out_box ==
	       AsciiGlyphWidth * AsciiGlyphHeight;
}

// 一行里每个像素都必须正好是该行该有的颜色：字形位是笔画色、空白位是纸色。
// 唯一豁免的是指针框内的像素——指针会移动，而且它自己的像素随后会被原样贴回。
//
// 注意这里绝不能跳过"异色像素"：被对话框压住的那一块恰恰就是异色像素，把它们
// 跳过等于把唯一的证据丢掉（面板纸色和对话框纸色同为 F3E3D2 时，那些像素连
// 颜色都判不出来）。所以对话框的边框、纸面一旦出现在某一行，那一行就整行不合格。
//
// 这是文字格 text_cell_clean_rows 的同一套判据，也是"停画被覆盖内容"的落点：
// 笔画位置上出现纸色，就是这一格被压住的直接证据，于是这一行停画；对话框消失
// 后笔画重新出现，这一行又变干净，绘制自然恢复。
uint16_t ascii_cell_clean_rows(const uint32_t* source, const int source_width,
                               const AsciiCell& cell,
                               const uint32_t background, const uint32_t ink,
                               const bool have_pointer, const int pointer_x,
                               const int pointer_y)
{
	uint8_t mask[AsciiGlyphBytes] = {};
	ascii_mask(static_cast<int>(cell.digit), mask);
	const auto* top = source +
	                  static_cast<size_t>(cell.y + ContentYOffset) *
	                          source_width +
	                  cell.x;
	const int box_left = pointer_x - PointerBoxSlack;
	const int box_top  = pointer_y - PointerBoxSlack;
	uint16_t rows = 0;
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const uint8_t bits = mask[row];
		const auto* line   = top + static_cast<size_t>(row) * source_width;
		const int y_fb     = static_cast<int>(cell.y) + ContentYOffset + row;
		bool clean         = true;
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			if (have_pointer) {
				const int x_fb = static_cast<int>(cell.x) + col;
				if (x_fb >= box_left &&
				    x_fb < box_left + PointerBoxWidth && y_fb >= box_top &&
				    y_fb < box_top + PointerBoxHeight) {
					continue;
				}
			}
			const bool ink_here = (bits & (0x80u >> col)) != 0;
			if (!colour_close(line[col], ink_here ? ink : background)) {
				clean = false;
				break;
			}
		}
		if (clean) {
			rows |= static_cast<uint16_t>(1u << row);
		}
	}
	return rows;
}

// Every 28-byte read of the font file reveals one glyph bitmap and its
// record number. The whole 28-byte bitmap is the key, so a lookup either
// finds the exact glyph or nothing at all; there is no hash collision to
// turn one character into another.
struct GlyphMaskHash {
	size_t operator()(const GlyphMask& mask) const noexcept
	{
		uint64_t hash = 1469598103934665603ull;
		for (const auto byte : mask) {
			hash ^= byte;
			hash *= 1099511628211ull;
		}
		return static_cast<size_t>(hash);
	}
};

std::unordered_map<GlyphMask, uint16_t, GlyphMaskHash> glyph_index = {};
// The other way round: the shape of a record, so a cell that knows which glyph
// the renderer blitted can compare itself against that glyph.
std::unordered_map<uint16_t, GlyphMask> record_masks = {};
// The second font file, 2.PAT: bitmap -> synthetic record and record -> bitmap.
// It is loaded once and survives a reset of the 1.PAT index, because the game
// never re-reads it through the hook that feeds the 1.PAT index.
std::unordered_map<GlyphMask, uint16_t, GlyphMaskHash> font2_index = {};
std::vector<GlyphMask> font2_masks = {};
bool font2_loaded                   = false;
uint32_t glyph_match_total = 0;
uint32_t glyph_miss_total  = 0;
uint32_t glyph_index_used  = 0;

void reset_glyph_index();

bool hd_enabled = false;
bool trace_enabled = false;
bool frame_dirty = true;

// 源帧未变时，至少每隔这么多帧才重新合成一次（见 SEA2_HD_WantsFrame）。
// 静态画面下把整帧合成与纹理上传压到原来的四分之一，状态机仍照常推进。
constexpr int StaticFrameInterval = 4;

uint16_t main_pspseg = 0;
int trace_event_count = 0;

// The game changes whole screens by rewriting every pixel with a brighter or
// darker value over a dozen frames. A single box cannot tell such a fade from
// artwork, and the average brightness alone cannot either: opening a dialog
// moves it as well. A fade repaints every part of the screen, so the frame is
// compared cell by cell with one a whole window of frames older. Only a change
// that covers most of the screen is a fade. The fade is stepped and each step
// is held for a few frames, hence the window instead of the previous frame.
constexpr int LumaCols        = 32;
constexpr int LumaRows        = 24;
constexpr int LumaCells       = LumaCols * LumaRows;
constexpr int LumaHistorySize = 8;
using LumaGrid = std::array<uint8_t, LumaCells>;
std::array<LumaGrid, LumaHistorySize> luma_history = {};
int luma_history_count = 0;
int luma_history_next  = 0;
bool screen_fading     = false;

// ---------------------------------------------------------------
// 场景识别
//
// 游戏每次换场景都先淡出到全黑再淡入，黑屏命中时置一次 pending，亮起后
// 等画面亮度稳定（淡入走完）再做一次判定。判定只读本帧已有的识别结果
// （整屏图 / 内景 / 头像框），不额外比对图像，也不改变任何绘制行为。
// ---------------------------------------------------------------
enum class Sea2Scene {
	Unknown,
	MainMenu,
	NewGame,
	Port,
	Sailing,
	Battle,
	Duel,
	// 酒馆赌博菜单（二十一点 / 骰子）整屏画面，底图为 GRAPH/graph-027。
	Gambling,
	Other,
};

// 识别后的场景；Unknown 表示换场景途中，尚未得出结论。
Sea2Scene sea2_scene      = Sea2Scene::Unknown;
// 建筑内不是独立场景，只是港口里的子状态：只有从港口进来才可能看到内景。
bool scene_in_building   = false;
// 港口一经确认，接下来这么多帧里继续找内景；找不到就把场景稳定为港口。
int building_probe_frames = 0;
// 上一次写进日志的子状态，用来在进出建筑时各打一条日志。
bool scene_building_reported = false;
// 这次黑屏之前停在哪个场景。读档、主菜单等界面偶尔也能匹配上某张内景，
// 有了它就能要求"内景必须紧接着港口"。
Sea2Scene scene_before_black = Sea2Scene::Unknown;
bool scene_probe_pending  = false;
Sea2Scene scene_probe_candidate = Sea2Scene::Unknown;
int scene_probe_stable    = 0;

// 暗处提前定案：非“其他”的结果连续两帧一致才定案。
constexpr int SceneProbeConfirmFrames = 2;
constexpr int SceneProbeTimeoutFrames = 240;
// 港口确认后，再给内景 30 帧机会；找不到就把场景稳定为港口。
constexpr int SceneBuildingEnterFrames = 30;
// 触发一次切换后这么多帧内不再重复触发，避免淡入过程中的回黑抖两下。
constexpr int SceneSwitchCooldown = 30;

const char* scene_name(const Sea2Scene scene)
{
	switch (scene) {
	case Sea2Scene::MainMenu: return "MainMenu";
	case Sea2Scene::NewGame: return "NewGame";
	case Sea2Scene::Port: return "Port";
	case Sea2Scene::Sailing: return "Sailing";
	case Sea2Scene::Battle: return "Battle";
	case Sea2Scene::Duel: return "Duel";
	case Sea2Scene::Gambling: return "Gambling";
	case Sea2Scene::Other: return "Other";
	case Sea2Scene::Unknown: break;
	}
	return "Unknown";
}

// 场景门控：打开后，稳态只跑该场景真正需要的管线；换场景后的识別期
// （scene_probe_pending / Unknown）仍然全部运行，否则永远判不出场景。
// 文字、数字、立绘、窗口、4x 兜底不受门控影响。
bool sea2_scene_gate_enabled = false;

bool scene_gate_detect_phase()
{
	return scene_probe_pending || sea2_scene == Sea2Scene::Unknown;
}

// GRAPH 管线（计算器 + 彩色事件插画）：
// - 计算器只在港口建筑内出现，港口主界面（非建筑内）不运行；
// - 事件插画还会在航海、战斗等场景出现，这些场景也运行 GRAPH 管线。
bool scene_gate_allows_graph_pictures()
{
	if (scene_gate_detect_phase()) {
		return false;
	}
	if (sea2_scene == Sea2Scene::Port) {
		return scene_in_building;
	}
	switch (sea2_scene) {
	case Sea2Scene::Sailing:
	case Sea2Scene::Battle:
	case Sea2Scene::Duel:
	case Sea2Scene::Other:
		return true;
	default:
		return false;
	}
}



// 舰船图：港口（船厂/舰队）、建筑内（造船厂）、海上（编成面板）
bool scene_gate_allows_ship_pictures()
{
	if (!sea2_scene_gate_enabled || scene_gate_detect_phase()) {
		return true;
	}
	return sea2_scene == Sea2Scene::Port ||
	       sea2_scene == Sea2Scene::Sailing;
}

// 面板数字补扫：左右信息面板在港口、建筑内、海上都会整块重绘。
bool scene_gate_allows_panel_scan()
{
	if (!sea2_scene_gate_enabled || scene_gate_detect_phase()) {
		return true;
	}
	return sea2_scene == Sea2Scene::Port ||
	       sea2_scene == Sea2Scene::Sailing;
}

// Set for the frames on which the character selection screen is up, that is
// when most of the six fixed portrait boxes are drawn.
bool portrait_scene_active = false;

// Set once the character selection screen is recognised, when the pointer was
// taken out of the game's own framebuffer for this visit of the screen.
bool scene_cursor_suppressed = false;

std::filesystem::path assets_root = "../assets/hd";
// 原图（游戏原始分辨率）统一放在 assets/original，高清替换图放在 assets/hd
// 的相同相对路径下。读取资源时先看 hd，没有同名文件才用 original。
std::filesystem::path assets_original_root = "../assets/original";

std::filesystem::path resolve_asset(const std::string& relative)
{
	std::error_code error;
	const auto high_path = assets_root / relative;
	if (std::filesystem::is_regular_file(high_path, error)) {
		return high_path;
	}
	return assets_original_root / relative;
}

std::array<Asset, Kao64EntryCount> assets = {};
std::deque<DrawCommand> draw_commands = {};

// The port screen is a 96x96 grid of 16x16 tiles that the game composes into a
// 1536x1536 map and scrolls through a 384x384 window at (96,48), one whole tile
// at a time. Both the map and the window are known from the game's own
// PORTMAP/PORTCHIP files, so the visible part can be drawn at 4x from a single
// image of the whole map: the offset is found by matching the frame against the
// reconstructed low resolution map, and every pixel the game painted on top of
// the map (the walking character, an item, the pointer) keeps the game's pixels.
constexpr int PortMapStep        = 16;
constexpr int PortMapGridSize    = 96;
constexpr int PortMapSize        = PortMapGridSize * PortMapStep;
constexpr int PortMapWindowX     = 96;
constexpr int PortMapWindowY     = 48;
constexpr int PortMapCells       = 24;
constexpr int PortMapWindowSize  = PortMapCells * PortMapStep;
constexpr int PortMapCellCount   = PortMapCells * PortMapCells;
constexpr int PortMapOffsetSteps = PortMapGridSize - PortMapCells;

// Both the map and the window are grid aligned, so one hash per 16x16 cell
// identifies the picture exactly: a cell either is that tile or it is not, and
// a window full of such cells pins where the map is to the tile.
//
// The window still is the map while most of its cells are, because the
// character, an item or a dialog only spoils the cells they cover.
constexpr int PortMapMinCells = (PortMapCellCount * 45) / 100;

// The game fades a screen in by rewriting the palette entry by entry over a
// handful of frames, so while it does, no colour of the window equals the stored
// map even though the picture is already complete. A palette is a function of
// the colour index, so two pixels that are the same colour stay the same while
// two different ones may become equal: the equality pattern of a cell only ever
// gains pairs during a fade, never loses them. Such a window is located with
// that pattern instead, which needs more of the cells to agree because the
// pattern is coarser than the colours it replaces.
constexpr int PortMapRelationMinCells = (PortMapCellCount * 55) / 100;

// A 16x16 cell has 15x16 right and 16x15 below neighbour pairs.
constexpr int PortMapRightBits  = PortMapStep * (PortMapStep - 1);
constexpr int PortMapRelationBits = 2 * PortMapRightBits;
constexpr int PortMapRelationWords = (PortMapRelationBits + 63) / 64;

// The offset in use is only kept while the window matches it almost entirely.
// The terrain repeats, so an offset that is a tile or two off still agrees with
// about half of the cells; keeping it there would draw the artwork at the wrong
// place and leave the rest of the window in the game's own resolution.
constexpr int PortMapKeepCells = (PortMapCellCount * 90) / 100;

// A picture that repeats all over the map pins nothing, so a window made of
// such cells cannot be located and is left alone.
constexpr size_t PortMapAnchorMax = 64;

// A cell that is only partly the map (the character stands in it) is still
// drawn pixel by pixel, but a cell that mostly shows something else (a dialog,
// a label) is left alone entirely so no map pixel leaks into it.
constexpr int PortMapPartialCell = (PortMapStep * PortMapStep) / 2;

// A message box painted over the port is one flat colour over a large area, and
// that paper is exactly one of the map's own colours - the cream of the sand.
// Read off the frame it therefore looks like a piece of the map, and the
// artwork's outlines would be drawn through the dialog. The map itself is
// dithered, so the very same colour never runs far: a pixel that sits in a long
// run both across and down is paper, not map.
constexpr int PortMapPanelRun = 24;

// The same paper hides a large part of the port, not just a strip of it: a
// message box or a menu can cover more than half of the window, and then neither
// the colours nor the equality pattern of the window describe the map any more
// and the port drops back to the game's own resolution for as long as the panel
// is open. The paper is a flat area and the map never is, so the cells that
// consist of it are recognised and left out of the score: what remains is the
// port, and the port is the map.
constexpr int PortMapPanelMinCells    = PortMapCellCount / 3;
constexpr int PortMapPanelMaxCells    = (PortMapCellCount * 3) / 4;
constexpr int PortMapPanelCellPixels  = (PortMapStep * PortMapStep * 3) / 4;
// The cells on the border of the box are only partly paper, so the very tile
// they hold no longer matches as a whole; the rest of the port does.
constexpr int PortMapPanelKeepPercent = 70;

// The game fades its whole palette out before it opens a building, and on the
// way to black the entries collapse: colours that the stored map keeps apart
// become one, the equality pattern of the cells changes and the port is no
// longer recognised although it is plainly still on screen. The port cannot
// move while the palette fades, so the offset of the frame before is kept. Less
// of the pattern has to hold for that, and only right after a frame that drew
// the port; a building, a shop or another screen does not share the pattern at
// all and is still left alone.
constexpr int PortMapBridgeMinCells = (PortMapCellCount * 45) / 100;

// A screen that went all the way to black holds one colour, and nothing of the
// port can be told apart in it any more.
constexpr int PortMapBridgeMinColours = 3;

// How many of the sampled pixels the mapping has to explain before it is
// trusted to describe a window that was not checked cell by cell.
constexpr int PortMapBridgeExplainedPercent = 80;

// Locating is a handful of cell comparisons now that the hashes exist, so a map
// that could not be found is looked for again on the next frame: the first
// frame of the map screen must not stay in the game's own resolution.
constexpr uint32_t PortMapRetryFrames = 0;

struct PortMap {
	uint32_t index = 0;
	// The reconstructed map, one 0x00RRGGBB per pixel, PortMapSize square.
	std::vector<uint32_t> pixels = {};
	// One hash per cell of the tile grid, plus where each picture repeats, so a
	// single distinctive cell is enough to find the offset.
	std::array<uint64_t, PortMapGridSize * PortMapGridSize> cells = {};
	std::unordered_map<uint64_t, std::vector<uint16_t>> cell_index = {};
	// The same grid, but built from the equality pattern of each cell instead of
	// its colours, so a window whose palette is still fading in is recognised.
	std::array<uint64_t, PortMapGridSize * PortMapGridSize> relation_hashes = {};
	std::unordered_map<uint64_t, std::vector<uint16_t>> relation_index = {};
	// The game recolours the whole port for each time of day. The artwork exists
	// once, for the palette it was drawn with, so it is scaled by the brightness
	// difference between this palette and that one.
	std::array<float, 3> gain = {1.0f, 1.0f, 1.0f};
	// The average colour the artwork has inside each flat colour of this map.
	// The artwork is far lighter there than the game's dithered map - black
	// outlines came out as a pale blue - so drawing it as it is makes the whole
	// port too bright. The average is computed once, from the map and the
	// artwork, and the artwork is then centred on the game's own colour.
	mutable bool art_means_ready = false;
	mutable std::unordered_map<uint32_t, std::array<float, 3>> art_means = {};
};

// The artwork and the brightness of the reference palette are shared by every
// time of day of the same map, because the artwork itself only exists once.
std::unordered_map<uint32_t, std::vector<uint32_t>> port_map_art = {};
std::unordered_map<uint32_t, std::array<float, 3>> port_map_palette = {};

std::vector<PortMap> port_maps = {};
bool port_maps_loaded         = false;
int port_map_selected         = -1;
bool port_map_visible         = false;
int port_map_offset_x         = 0;
int port_map_offset_y         = 0;
uint32_t port_map_retry       = 0;
// One byte per pixel of the window: set when the game painted a panel there,
// both across and down; see port_panel_mask().
std::array<uint8_t, PortMapWindowSize * PortMapWindowSize> port_map_panel = {};
bool port_map_panel_ready = false;
// Whether the previous frame drew the port, so a frame that loses it is logged
// once per transition instead of once per frame of a fade.
bool port_map_drew_last = false;
// The game fades the screen out on its way into a building, and the map is still
// there while it does. The window is then a darker copy of the map rather than
// an exact one, and the artwork follows that brightness instead of stepping
// aside for the game's own pixels.
std::array<float, 3> port_map_fade = {1.0f, 1.0f, 1.0f};
// Set when the window was located by the equality pattern of its cells because
// its palette is not one of the stored ones. The map is then drawn through the
// palette read off the frame itself: every colour of the map has exactly one
// colour on screen, so the artwork keeps the screen's colours and only adds the
// detail, whatever the palette has become.
bool port_map_measured = false;
std::vector<std::pair<uint32_t, uint32_t>> port_map_palette_pairs = {};


uint32_t composite_count = 0;
// 距离上一次整屏黑过了多少帧。面板扫描与"这一格是不是刚 blit 上来"共用。
uint32_t frames_since_black = 0;
// 本场景里已经认出来的面板格子给出的笔画色/纸色。
uint32_t ascii_panel_ink = 0;
uint32_t ascii_panel_bg  = 0;
bool ascii_panel_valid   = false;
// 换场景后，面板上还没认出足够的数字前，画面一变就重扫一次（次数有上限）。
bool panel_scan_pending = false;
uint64_t panel_scan_hash = 0;
int panel_scan_count     = 0;

// 新游戏角色资料框：游戏把选中角色的立绘画在 (256,48)，资料框固定在下面这块
// 矩形里。框体用横向带状擦除动画开合，窗口跟踪经常登记不全（外框还会被六固定
// 头像的装饰框切开），所以在这张立绘还活着时，直接把这块矩形当作盖在底图上的
// 窗口，底图与六固定头像的装饰外框都不能再铺到这里。
constexpr int ProfileDialogLeft   = 240;
constexpr int ProfileDialogTop    = 72;
constexpr int ProfileDialogRight  = 608;
constexpr int ProfileDialogBottom = 312;
constexpr uint16_t ProfileDialogPortraitX = 256;
constexpr uint16_t ProfileDialogPortraitY = 48;
// 资料框的立绘最近一次真正被画上去的帧。
uint32_t profile_dialog_paint_frame = 0;

// 资料框当前这一帧占住的纸面范围（屏幕坐标）。常量描述的是框体最大矩形，
// 开合动画期间纸面还没铺满它：这时候把整个矩形都纳入恢复，还没被纸面盖住
// 的底图会被提前退回 4 倍原始像素（实测展开过程中左边一大片地图先变低清）。
// 纸面范围由 draw_frame_picture 里的纸面扫描逐帧给出，只在确认"纸面确实在
// 屏上"（或刚消失几帧）时采信。
int profile_paper_left        = ProfileDialogLeft;
int profile_paper_top         = ProfileDialogTop;
int profile_paper_right       = ProfileDialogRight;
int profile_paper_bottom      = ProfileDialogBottom;
bool profile_paper_rect_valid = false;
uint32_t profile_paper_frame  = 0;

// 上一帧的纸面矩形与它最后一次变动的帧号。开合动画一帧画 / 擦一条横带，
// 矩形逐帧变动；框体稳定开着时矩形纹丝不动。部分遮挡识别靠它区分"动画中"
// 与"稳定开着"：动画中框内不放行部分遮挡，稳定时维持原有行为。
int    profile_paper_prev_left   = -1;
int    profile_paper_prev_top    = -1;
int    profile_paper_prev_right  = -1;
int    profile_paper_prev_bottom = -1;
uint32_t profile_paper_moved_frame = 0;


// 本帧纸面的逐格掩码（屏幕坐标，1 = 这一格确实被纸带盖住）。否决底图记账
// 只用它，不用包围盒：开合动画是一帧画 / 擦一条横带，包围盒会把"底图已经
// 露出来、却夹在两条纸带之间"的格子也算成纸面，那些底图就被写回 4 倍原
// 像素——表现为展开时中间一块提前变低清、关闭时迟迟不恢复高清。掩码按行
// 记录纸带跨过的范围，底图露出来的位置一格都不标。
std::vector<uint8_t> profile_paper_mask;

// 外扩量：
//  - 纸面本身（否决"这格还是底图"的记账）只外扩 2 像素，框体描边之外仍是底图；
//  - 恢复范围要把描边 / 阴影 / 右侧卷轴装饰包进来（实测纸面左 247、外框 240，
//    右缘装饰到 615），否则边缘会被底图高清盖住或者反过来漏掉；
//  - 取消装饰外框保护的范围按资料框实际外框取 8 像素（约 7 像素 + 1 像素余量），
//    必须小于恢复范围。以前取 18 大于恢复的 16：资料框展开时纸面还没扫到最右
//    头像（x=512，外框左缘约 504），18 像素的矩形已经先到，把外框提前压成 4×
//    原像素，留下最右头像左侧的窄原图条；16～18 那圈也不在恢复范围内。
//    现在 8 < 16，被抑制的外框像素全部落在恢复范围内，边界也不忽明忽暗。
// 三者都夹在资料框常量附近，检歪了也不会扩成一大片。
constexpr int ProfilePaperGuard         = 2;
constexpr int ProfileDialogSkipGuard    = 8;
constexpr int ProfileDialogRestoreGuard = 16;

// 资料框纸面矩形，guard 为外扩量；纸面不在屏上时返回 false。
bool profile_dialog_rect(int& x0, int& y0, int& x1, int& y1, const int guard)
{
	if (!profile_paper_rect_valid) {
		return false;
	}
	x0 = std::max(profile_paper_left - guard, ProfileDialogLeft - 12);
	y0 = std::max(profile_paper_top - guard, ProfileDialogTop - 12);
	x1 = std::min(profile_paper_right + guard, ProfileDialogRight + 16);
	y1 = std::min(profile_paper_bottom + guard, ProfileDialogBottom + 12);
	return true;
}

bool profile_dialog_open()
{
	return profile_dialog_paint_frame != 0 &&
	       composite_count - profile_dialog_paint_frame <= 12;
}

// 纸面是否正处在开合带状动画中：矩形最近还在变动，或立绘刚画完。
bool profile_paper_animating()
{
	return profile_paper_rect_valid &&
	       (composite_count - profile_paper_moved_frame <= 3 ||
	        profile_dialog_open());
}

// 临时取证（查完"标点先于文字显示"后删除）：文字格（角色坐标，y 需加
// ContentYOffset 换算成屏幕坐标）是否落在资料框矩形一带。
bool sea2_in_profile_band(const uint16_t x, const uint16_t y)
{
	const int sy = static_cast<int>(y) + ContentYOffset;
	return x >= ProfileDialogLeft - 12 && x < ProfileDialogRight + 16 &&
	       sy >= ProfileDialogTop - 12 && sy < ProfileDialogBottom + 12;
}

// 临时取证（查完"标点先于文字显示"后删除）：记录号换字形，越界返回 0。
uint32_t sea2_trace_record_char(const uint16_t record)
{
	if (record < sea2_glyph_map::FirstRecord ||
	    record >= sea2_glyph_map::FirstRecord +
	                   static_cast<uint16_t>(sea2_glyph_map::RecordCount)) {
		return 0;
	}
	return sea2_glyph_map::kEntries[record - sea2_glyph_map::FirstRecord]
	        .traditional;
}

bool inside_profile_dialog(const int sx, const int sy)
{
	int x0 = 0;
	int y0 = 0;
	int x1 = 0;
	int y1 = 0;
	if (!profile_dialog_rect(x0, y0, x1, y1, ProfileDialogSkipGuard)) {
		return false;
	}
	return sx >= x0 && sx < x1 && sy >= y0 && sy < y1;
}

// 资料框最大矩形：否决写追踪候选窗口时用。开合动画的每个中间态都在这个范围
// 里，不能靠"当前纸面"判断。
bool inside_profile_outer_rect(const int sx, const int sy)
{
	return sx >= ProfileDialogLeft && sx < ProfileDialogRight &&
	       sy >= ProfileDialogTop && sy < ProfileDialogBottom;
}

// 资料框外框固定矩形：纸面 / 装饰外框 / 右侧卷轴装饰都落在这个范围里（取
// profile_dialog_rect 的外框钳位边界）。与 inside_profile_dialog / 纸面掩码不同，
// 它不依赖本帧纸面扫描状态，开合动画期间同样成立。环带救底图用它做排除：
// 纸面与装饰外框是均匀色覆盖物，关系位恒为（等于右邻、等于下邻），而参考
// 底图同关系位像素过半（实测环带邻域 56%~65%），关系位判据会把一半以上的
// 覆盖物像素放行成高清底图，表现为是/否框周边一圈穿透。
bool inside_profile_outer_frame(const int sx, const int sy)
{
	return sx >= ProfileDialogLeft - 12 && sx < ProfileDialogRight + 16 &&
	       sy >= ProfileDialogTop - 12 && sy < ProfileDialogBottom + 12;
}

// How many frames in a row the six portrait boxes stopped carrying a picture as
// dense as the frozen one, and whether the screen has already shown a lit frame
// since the last black one.
int scene_lost_frames     = 0;
bool screen_has_been_lit  = false;
// 刚触发过一次切换，暂不再触发。
int scene_switch_cooldown = 0;
// 建筑内连续多少帧没认出内景：连续几帧就说明已经离开建筑。
int interior_miss_frames = 0;
// 退出建筑转场帧章：内景 miss 计数期间（含触发翻转的那一帧）盖为当前帧号。
// 转场里游戏正整屏重画菜单露出的底图，这批像素与自举参考短暂失配，第1层
// 会误判成覆盖物而保持低清；保高清掩码只拦第2层写回、拦不住第1层不画。
// 第1层据此章在掩码矩形内无条件画高清，盖过失配窗口。初值为不可能的
// 帧号，未盖章时永不等于当前帧。
unsigned long long scene_exit_hd_force_frame = ~0ull;

// The character selection screen is over: its commands are dropped for good, so
// nothing of that screen can be painted over the next one. The game re-adds the
// commands by itself if the screen is ever entered again.
void drop_scene_commands()
{
	const auto before = draw_commands.size();
	if (before == 0) {
		return;
	}
	draw_commands.erase(std::remove_if(draw_commands.begin(),
	                                   draw_commands.end(),
	                                   [](const DrawCommand& command) {
		                                   return is_scene_portrait_box(command);
	                                   }),
	                    draw_commands.end());
	portrait_scene_active    = false;
	scene_cursor_suppressed  = false;
	scene_lost_frames        = 0;
	// 离开选人界面后资料框矩形不再有意义，回退到常量，免得拿到下一屏去用。
	profile_paper_rect_valid   = false;
	profile_paper_frame        = 0;
	profile_paper_left         = ProfileDialogLeft;
	profile_paper_top          = ProfileDialogTop;
	profile_paper_right        = ProfileDialogRight;
	profile_paper_bottom       = ProfileDialogBottom;
	profile_dialog_paint_frame = 0;
}

// One-off reconnaissance: aggregate executed string instructions by
// (code address, source segment). A glyph blitter stands out because its
// source offset sweeps a wide range inside the font buffer.
struct StringOpSite {
	bool used = false;
	uint16_t cs = 0;
	uint16_t ip = 0;
	uint16_t ds = 0;
	uint16_t es = 0;
	uint32_t count = 0;
	uint32_t min_si = 0xffffffff;
	uint32_t max_si = 0;
	uint32_t min_di = 0xffffffff;
	uint32_t max_di = 0;
	uint8_t opcode = 0;
};

constexpr size_t StringOpTableSize = 16384;
constexpr uint32_t StringOpDumpInterval = 300;
constexpr uint32_t StringOpDumpEveryOps = 2000000;
std::array<StringOpSite, StringOpTableSize> string_op_table = {};
uint32_t string_op_frames = 0;
uint32_t string_op_total = 0;

// Glyph-sized blits land here: the generic planar blitter loads its source
// pointer at IP 0x02B3. Text glyphs are 2 bytes wide and 16 rows tall.
struct GlyphBlitSite {
	bool used = false;
	uint16_t ds = 0;
	uint16_t src = 0;
	uint32_t count = 0;
	uint16_t min_x = 0xffff;
	uint16_t max_x = 0;
	uint16_t min_y = 0xffff;
	uint16_t max_y = 0;
};

constexpr size_t GlyphBlitTableSize = 32768;
std::array<GlyphBlitSite, GlyphBlitTableSize> glyph_blit_table = {};
uint32_t glyph_blit_total = 0;

struct BlitShape {
	bool used = false;
	uint16_t width = 0;
	uint16_t height = 0;
	uint32_t count = 0;
	uint16_t min_src = 0xffff;
	uint16_t max_src = 0;
	uint16_t ds = 0;
	uint16_t min_x = 0xffff;
	uint16_t max_x = 0;
	uint16_t min_y = 0xffff;
	uint16_t max_y = 0;
};

constexpr size_t BlitShapeTableSize = 4096;
std::array<BlitShape, BlitShapeTableSize> blit_shape_table = {};
uint16_t sea2_font_handle = 0xffff;

// 句柄 -> 文件名，用来在读取时判断是哪个资源文件、读了哪个偏移。
std::unordered_map<uint16_t, std::string> sea2_dos_names = {};

// Code addresses executed right after a 28-byte font glyph read.
struct GlyphSite {
	bool used = false;
	uint16_t cs = 0;
	uint16_t ip = 0;
	uint32_t count = 0;
};

constexpr size_t GlyphSiteTableSize = 8192;
std::array<GlyphSite, GlyphSiteTableSize> glyph_site_table = {};

// Return addresses found on the stack when a 28-byte font glyph is read.
struct GlyphCaller {
	bool used = false;
	uint16_t cs = 0;
	uint16_t ip = 0;
	uint32_t count = 0;
};

constexpr size_t GlyphCallerTableSize = 4096;
std::array<GlyphCaller, GlyphCallerTableSize> glyph_caller_table = {};

// Raw stack window captured on the first glyph reads, so the real call chain
// can be reconstructed without guessing the frame layout.
struct StackSample {
	uint16_t ss = 0;
	uint16_t sp = 0;
	uint16_t ax = 0;
	uint16_t bx = 0;
	uint16_t cx = 0;
	uint16_t dx = 0;
	uint16_t ds = 0;
	std::array<uint16_t, 16> words = {};
};

constexpr size_t StackSampleCount = 64;
std::array<StackSample, StackSampleCount> stack_samples = {};
size_t stack_sample_total = 0;

// Bytes at the caller address captured while the read is happening, so later
// memory changes cannot hide the instruction that performed the call.
std::array<std::array<uint8_t, 32>, StackSampleCount> caller_bytes = {};

// Execution history captured right before the DOS read wrapper executes its
// INT 21h, which shows the real caller without relying on frame layout.
struct Int21Sample {
	uint16_t ss = 0;
	uint16_t sp = 0;
	uint16_t bx = 0;
	uint16_t cx = 0;
	uint16_t dx = 0;
	std::array<uint32_t, 48> history = {};
};

constexpr size_t Int21SampleCount = 8;
std::array<Int21Sample, Int21SampleCount> int21_samples = {};
size_t int21_sample_total = 0;

// Raw arguments captured at the two text blitter entry points selected by
// the far-call table at DS:0x8A78.
struct BlitterSample {
	uint16_t ip = 0;
	uint16_t bp = 0;
	uint16_t ax = 0;
	uint16_t bx = 0;
	uint16_t cx = 0;
	uint16_t dx = 0;
	uint16_t si = 0;
	uint16_t di = 0;
	uint16_t es = 0;
	uint16_t ds = 0;
	std::array<uint16_t, 10> args = {};
	std::array<uint8_t, 32> glyph = {};
};

constexpr size_t BlitterSampleCount = 64;
std::array<BlitterSample, BlitterSampleCount> blitter_samples = {};
size_t blitter_sample_total = 0;
size_t blitter_entry_total = 0;

constexpr uint16_t BlitterEntryA = 0x0636;
constexpr uint16_t BlitterEntryB = 0x0653;

// Callers of the BIOS keyboard service, aggregated by code address. The
// password screen polls the keyboard from a small input loop.
struct KeySite {
	bool used = false;
	uint16_t cs = 0;
	uint16_t ip = 0;
	uint32_t count = 0;
	uint8_t last_ah = 0;
	uint16_t last_ax = 0;
};

constexpr size_t KeySiteTableSize = 4096;
std::array<KeySite, KeySiteTableSize> key_site_table = {};
uint32_t key_site_total = 0;

// Callers of individual DOS services, keyed by function number.
struct DosCallSite {
	bool used = false;
	uint16_t cs = 0;
	uint16_t ip = 0;
	uint8_t ah = 0;
	uint32_t count = 0;
};

constexpr size_t DosCallTableSize = 8192;
std::array<DosCallSite, DosCallTableSize> dos_call_table = {};
uint32_t dos_call_total = 0;

// Sampled instruction addresses: a coarse profile that exposes the idle
// polling loop sitting on the password screen.
struct HotSite {
	bool used = false;
	uint16_t cs = 0;
	uint16_t ip = 0;
	uint32_t count = 0;
};

constexpr size_t HotSiteTableSize = 16384;
std::array<HotSite, HotSiteTableSize> hot_site_table = {};
uint32_t hot_site_total = 0;

// Stack frame seen when the password screen routine is entered.
struct EntrySample {
	uint16_t cs = 0;
	uint16_t ip = 0;
	uint16_t ss = 0;
	uint16_t sp = 0;
	std::array<uint16_t, 12> words = {};
};

constexpr size_t EntrySampleCount = 32;
std::array<EntrySample, EntrySampleCount> entry_samples = {};
size_t entry_sample_total = 0;

// 16x16 glyph bitmaps copied from 2.PAT; used to locate the resident font.
struct FontSignature {
	uint16_t glyph;
	std::array<uint8_t, 32> bytes;
};

constexpr size_t FontSignatureCount = 5;
const std::array<FontSignature, FontSignatureCount> font_signatures = {{
        {0,
         {0x00, 0x08, 0x10, 0x08, 0x10, 0x08, 0x08, 0x10, 0x04, 0x10, 0x02, 0x20,
          0x01, 0x40, 0x00, 0x80, 0x01, 0x40, 0x02, 0x20, 0x04, 0x10, 0x18, 0x0c,
          0x60, 0x03, 0x00, 0x00, 0x08, 0x00, 0x08, 0x00}},
        {1700,
         {0x13, 0xfe, 0x10, 0xa8, 0x11, 0x24, 0x12, 0x22, 0x14, 0x21, 0x10, 0x20,
          0x10, 0x48, 0x10, 0x48, 0x13, 0xcf, 0x18, 0x48, 0x54, 0x48, 0x53, 0xcf,
          0x50, 0x48, 0x10, 0x48, 0x11, 0xcf, 0x16, 0x48}},
        {3400,
         {0x24, 0x44, 0x7e, 0x7c, 0x24, 0x10, 0x24, 0xfe, 0x24, 0x92, 0x24, 0xfe,
          0x48, 0x10, 0x30, 0xfe, 0x18, 0x20, 0x25, 0xff, 0x40, 0x44, 0x01, 0x82,
          0x20, 0x00, 0x23, 0xff, 0x2a, 0x00, 0x7a, 0x44}},
        {5100,
         {0x7f, 0x28, 0x0a, 0x28, 0x29, 0x44, 0x48, 0x83, 0x00, 0x80, 0x7f, 0xff,
          0x42, 0x21, 0x44, 0x39, 0x00, 0x00, 0x3e, 0xfe, 0x08, 0x82, 0x08, 0xfe,
          0x2e, 0x82, 0x28, 0xfe, 0x28, 0x28, 0x2e, 0x49}},
        {6699,
         {0x4d, 0x2f, 0x71, 0xea, 0x04, 0x0f, 0x12, 0xaa, 0x49, 0x5f, 0x41, 0x08,
          0x10, 0x84, 0x23, 0xe8, 0x68, 0x1a, 0x13, 0xe4, 0x25, 0x49, 0x7d, 0xdf,
          0x54, 0x15, 0x54, 0x95, 0x3f, 0xfe, 0x20, 0x82}},
}};


template <size_t N>
bool signature_matches(uint16_t loadseg, uint16_t ip,
                       const std::array<uint8_t, N>& signature)
{
	for (size_t i = 0; i < N; ++i) {
		if (i == 20 || i == 21) {
			continue;
		}
		const auto address = PhysicalMake(loadseg, static_cast<uint16_t>(ip + i));
		if (mem_readb(address) != signature[i]) {
			return false;
		}
	}
	return true;
}

bool main_entrypoints_match(const uint16_t loadseg)
{
	return signature_matches(loadseg, Kao64Entry, Kao64Signature) &&
	       signature_matches(loadseg, Kao48Entry, Kao48Signature);
}

void reset_assets()
{
	for (auto& asset : assets) {
		asset = {};
	}
	glyph_atlas = {};
	text_cells.clear();
	ascii_cells.clear();
	pending_glyph_record = 0;
	reset_glyph_index();
	port_maps.clear();
	port_map_art.clear();
	port_map_palette.clear();
	port_maps_loaded = false;
	port_map_selected = -1;
	port_map_visible = false;
	port_map_fade = {1.0f, 1.0f, 1.0f};
	port_map_measured = false;
	port_map_palette_pairs.clear();
	port_map_retry = 0;
	port_map_panel_ready = false;
	port_map_drew_last = false;
	reset_graph_arts();
	reset_yesno_art();
}

const Asset* get_kao64_asset(const uint16_t entry)
{
	assert(entry < assets.size());
	auto& asset = assets[entry];
	if (asset.state == AssetState::Loaded) {
		return &asset;
	}
	if (asset.state == AssetState::Missing) {
		return nullptr;
	}

	// A missing or invalid asset is remembered so we never retry disk I/O on
	// every frame. The untouched 4x source frame remains as the fallback.
	asset.state = AssetState::Missing;

	char filename[16] = {};
	std::snprintf(filename, sizeof(filename), "%03u.png", entry);
	const auto path = resolve_asset("KAO/portraits/" +
	                                std::string(filename));
	const auto path_string = path.string();

	auto* loaded = IMG_Load(path_string.c_str());
	if (!loaded) {
		LOG_WARNING("SEA2HD: Cannot load KAO entry %u: %s", entry, IMG_GetError());
		return nullptr;
	}

	auto* converted = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
	SDL_FreeSurface(loaded);
	if (!converted) {
		LOG_WARNING("SEA2HD: Cannot decode KAO entry %u as RGBA: %s",
		            entry,
		            SDL_GetError());
		return nullptr;
	}

	if (converted->w != Kao64Width * HdScale ||
	    converted->h != Kao64Height * HdScale) {
		LOG_WARNING("SEA2HD: KAO entry %u has invalid dimensions %dx%d",
		            entry,
		            converted->w,
		            converted->h);
		SDL_FreeSurface(converted);
		return nullptr;
	}

	if (SDL_LockSurface(converted) != 0) {
		LOG_WARNING("SEA2HD: Cannot lock KAO entry %u: %s", entry, SDL_GetError());
		SDL_FreeSurface(converted);
		return nullptr;
	}

	asset.rgba.resize(static_cast<size_t>(converted->w) * converted->h * 4);
	for (int y = 0; y < converted->h; ++y) {
		const auto* src = static_cast<const uint8_t*>(converted->pixels) +
		                  y * converted->pitch;
		std::memcpy(asset.rgba.data() + static_cast<size_t>(y) * converted->w * 4,
		            src,
		            static_cast<size_t>(converted->w) * 4);
	}

	SDL_UnlockSurface(converted);
	SDL_FreeSurface(converted);

	asset.state = AssetState::Loaded;
	LOG_MSG("SEA2HD: Loaded KAO entry %u as 256x320 RGBA", entry);
	return &asset;
}

// Every portrait file is decoded once, when the game itself starts. Decoding on
// first use puts the disk read and the PNG decode into the frame that first
// shows the portrait, which costs a visible moment on the character selection
// screen; doing it up front leaves that screen untouched. The files are found
// through the directory, so an absent HD portrait is not even looked for.
void preload_kao64_assets()
{
	const auto dir = assets_original_root / "KAO" / "portraits";
	std::error_code error;
	const auto started = SDL_GetTicks64();

	auto loaded = 0u;
	for (const auto& file : std::filesystem::directory_iterator(dir, error)) {
		const auto name = file.path().filename().string();
		if (name.size() != 7 || name.compare(3, 4, ".png") != 0) {
			continue;
		}
		int entry  = 0;
		bool valid = true;
		for (auto i = 0; i < 3; ++i) {
			const auto digit = name[static_cast<size_t>(i)];
			if (digit < '0' || digit > '9') {
				valid = false;
				break;
			}
			entry = entry * 10 + (digit - '0');
		}
		if (!valid || entry >= Kao64EntryCount) {
			continue;
		}
		if (get_kao64_asset(static_cast<uint16_t>(entry))) {
			++loaded;
		}
	}

	if (error) {
		LOG_WARNING("SEA2HD: Cannot scan KAO portraits in %s: %s",
		            dir.string().c_str(),
		            error.message().c_str());
		return;
	}
	LOG_MSG("SEA2HD: Preloaded %u KAO portraits in %llu ms",
	        loaded,
	        static_cast<unsigned long long>(SDL_GetTicks64() - started));
}

void record_kao64_command()
{
	// The original blitter rejects the draw unless the complete 64x80 image
	// fits in its 640x400 content area. AX is a VGA byte-x coordinate.
	if (reg_bx >= assets.size() || reg_ax > VgaWidth / 8 - Kao64Width / 8 ||
	    reg_dx > VgaHeight - ContentYOffset - Kao64Height) {
		return;
	}

	DrawCommand command = {};
	command.entry = reg_bx;
	command.x = static_cast<uint16_t>(reg_ax * 8);
	command.y = reg_dx;

	for (auto it = draw_commands.begin(); it != draw_commands.end();) {
		if (it->x != command.x || it->y != command.y) {
			++it;
			continue;
		}
		// The game blits the same portrait into the same box over and over.
		// Keeping the command keeps the first reference; rebuilding it would
		// hand the box's current contents another chance to become the
		// reference, including the frame that erases the window.
		if (it->entry == command.entry) {
			// 对话框里的立绘会被游戏重画（资料框展开 / 收起、提示行出现），
			// 旧参考可能来自开合动画的中间帧，之后永久匹配失败，头像就停在
			// 低清。游戏刚在同一位置重画了这张图，从这一帧重新校验是安全的；
			// 六固定选框由场景规则单独跟踪，不能在这里重置。
			if (!is_scene_portrait_box(*it)) {
				it->locked       = false;
				it->reported     = false;
				it->matched_last = false;
				it->masked_last  = false;
				it->painted_last = false;
				it->stable       = 0;
				it->updates      = 0;
				it->relocks      = 0;
				it->pixels_valid = false;
				it->overlay_like = false;
				it->covered.fill(0);
			}
			frame_dirty = true;
			return;
		}
		it = draw_commands.erase(it);
	}
	if (draw_commands.size() == MaxDrawCommands) {
		draw_commands.pop_front();
	}
	draw_commands.push_back(std::move(command));

	// The character selection screen is the only screen that blits portrait
	// after portrait into the six fixed boxes. The pointer is taken out of the
	// game's own framebuffer right there - before any box is compared - which
	// is what the screen looks like when it is entered from the keyboard. The
	// driver brings the pointer back as soon as the mouse is moved.
	if (!scene_cursor_suppressed && is_scene_portrait_box(draw_commands.back())) {
		int scene_boxes = 0;
		for (const auto& other : draw_commands) {
			if (is_scene_portrait_box(other)) {
				++scene_boxes;
			}
		}
		if (scene_boxes >= KaoSceneMinIntactBoxes) {
			scene_cursor_suppressed = true;
			MOUSEDOS_SuppressCursorUntilMove();
		}
	}

	frame_dirty = true;
}

const uint32_t* kao_box_origin(const DrawCommand& command, const uint32_t* source,
                               const int source_width)
{
	return source +
	       static_cast<size_t>(command.y + ContentYOffset) * source_width + command.x;
}

struct RelationChange {
	int equal_to_different    = 0;
	int different_to_equal    = 0;

	int total() const
	{
		return equal_to_different + different_to_equal;
	}
};

RelationChange compare_relation_bits(
        const std::array<uint8_t, KaoRelationBytes>& reference,
        const std::array<uint8_t, KaoRelationBytes>& current)
{
	RelationChange change = {};
	for (size_t i = 0; i < reference.size(); ++i) {
		const auto ref_byte = reference[i];
		const auto cur_byte = current[i];
		for (auto diff = static_cast<uint8_t>(ref_byte ^ cur_byte); diff != 0;
		     diff &= static_cast<uint8_t>(diff - 1)) {
			// The lowest set bit of `diff` names the pair that disagrees.
			const auto mask = static_cast<uint8_t>(diff & (~diff + 1));
			(0 != (ref_byte & mask) ? change.different_to_equal
			                        : change.equal_to_different) += 1;
		}
	}
	return change;
}

#pragma endregion

// ============================================================================
// 模块 2 · 立绘与面板像素比对
// 参考图拟合、外来像素标记、邻域关系签名、立绘框与面板像素判定。
// ============================================================================
#pragma region Module 2 - Portraits and panel pixels
uint32_t channel_sum(const uint32_t pixel)
{
	return ((pixel >> 16) & 0xff) + ((pixel >> 8) & 0xff) + (pixel & 0xff);
}

void capture_box_pixels(const uint32_t* region, const int stride,
                        DrawCommand& command)
{
	for (int row = 0; row < Kao64Height; ++row) {
		const auto* line = region + static_cast<size_t>(row) * stride;
		auto* target = command.pixels.data() + static_cast<size_t>(row) * Kao64Width;
		std::copy(line, line + Kao64Width, target);
	}
	command.pixels_valid = true;
}

// Least-squares fit of the stored picture onto the current frame, per channel:
// current = gain * stored + offset. Accumulated over pixels, solved afterwards.
struct FitSums {
	std::array<uint64_t, 3> stored     = {};
	std::array<uint64_t, 3> actual     = {};
	std::array<uint64_t, 3> stored_sq  = {};
	std::array<uint64_t, 3> stored_act = {};
	uint64_t samples                   = 0;
};

struct ChannelFit {
	double gain   = 1.0;
	double offset = 0.0;
};

template <typename Accept>
void accumulate_fit(const uint32_t* ref, const uint32_t* line, const int width,
                    Accept&& accept, FitSums& sums)
{
	for (int col = 0; col < width; ++col) {
		if (!accept(ref[col], line[col])) {
			continue;
		}
		for (auto channel = 0; channel < 3; ++channel) {
			const auto shift  = channel * 8;
			const auto stored = (ref[col] >> shift) & 0xff;
			const auto actual = (line[col] >> shift) & 0xff;
			sums.stored[channel] += stored;
			sums.actual[channel] += actual;
			sums.stored_sq[channel] += static_cast<uint64_t>(stored) * stored;
			sums.stored_act[channel] += static_cast<uint64_t>(stored) * actual;
		}
		++sums.samples;
	}
}

std::array<ChannelFit, 3> solve_fit(const FitSums& sums)
{
	std::array<ChannelFit, 3> fit = {};
	if (sums.samples == 0) {
		return fit;
	}
	const auto sample_count = static_cast<double>(sums.samples);
	for (auto channel = 0; channel < 3; ++channel) {
		double gain = 1.0;
		const auto spread = sample_count *
		                            static_cast<double>(sums.stored_sq[channel]) -
		                    static_cast<double>(sums.stored[channel]) *
		                            static_cast<double>(sums.stored[channel]);
		if (spread > 1.0) {
			gain = (sample_count * static_cast<double>(sums.stored_act[channel]) -
			        static_cast<double>(sums.stored[channel]) *
			                static_cast<double>(sums.actual[channel])) /
			       spread;
			gain = std::clamp(gain, 0.0, 4.0);
		}
		auto offset = (static_cast<double>(sums.actual[channel]) -
		               gain * static_cast<double>(sums.stored[channel])) /
		              sample_count;
		fit[channel] = {gain, std::clamp(offset, -255.0, 255.0)};
	}
	return fit;
}

double pixel_deviation(const uint32_t stored, const uint32_t actual,
                       const std::array<ChannelFit, 3>& fit)
{
	double difference = 0.0;
	for (auto channel = 0; channel < 3; ++channel) {
		const auto shift = channel * 8;
		const auto ref   = (stored >> shift) & 0xff;
		const auto cur   = (actual >> shift) & 0xff;
		auto deviation = fit[channel].gain * static_cast<double>(ref) +
		                 fit[channel].offset - static_cast<double>(cur);
		if (deviation < 0.0) {
			deviation = -deviation;
		}
		difference += deviation;
	}
	return difference;
}

// Pixels of the box that no longer belong to the stored picture, marked one by
// one, plus whether they form a solid block. A window, a label or the pointer is
// not part of the brightness fit and still stands out; a fade is absorbed by it.
int mark_foreign_pixels(
        const uint32_t* region, const int stride,
        const std::array<uint8_t, KaoRelationBytes>& current, DrawCommand& command)
{
	command.covered.fill(0);
	command.overlay_like = false;
	if (!command.pixels_valid) {
		return 0;
	}

	FitSums all_sums = {};
	for (int row = 0; row < Kao64Height; ++row) {
		const auto* line = region + static_cast<size_t>(row) * stride;
		const auto* ref = command.pixels.data() +
		                  static_cast<size_t>(row) * Kao64Width;
		accumulate_fit(ref, line, Kao64Width,
		               [](uint32_t, uint32_t) { return true; }, all_sums);
	}
	if (all_sums.samples == 0) {
		return 0;
	}
	const auto current_total   = all_sums.actual[0] + all_sums.actual[1] +
	                             all_sums.actual[2];
	const auto reference_total = all_sums.stored[0] + all_sums.stored[1] +
	                             all_sums.stored[2];
	if (reference_total == 0 || current_total == 0) {
		// A cleared or black box holds nothing of the picture at all.
		command.covered.fill(1);
		return Kao64Width * Kao64Height;
	}

	// current = gain * stored + offset, per channel. An unfinished fade or a box
	// whose pixels were copied while the game was still drawing it is exactly
	// such a transform; a window or a dialog is not.
	using BrightnessFit = std::array<ChannelFit, 3>;

	const auto solve_brightness = [&all_sums, region, stride, &command]() {
		BrightnessFit mapping = solve_fit(all_sums);
		FitSums inlier_sums = {};
		for (int row = 0; row < Kao64Height; ++row) {
			const auto* line = region + static_cast<size_t>(row) * stride;
			const auto* ref  = command.pixels.data() +
			                  static_cast<size_t>(row) * Kao64Width;
			accumulate_fit(
			        ref, line, Kao64Width,
			        [&mapping](const uint32_t stored, const uint32_t actual) {
				        return pixel_deviation(stored, actual, mapping) <=
				               KaoFitInlierTolerance;
			        },
			        inlier_sums);
		}
		if (static_cast<uint64_t>(KaoMinFitInlierRatio) * all_sums.samples <=
		    inlier_sums.samples * 100) {
			mapping = solve_fit(inlier_sums);
		}
		return mapping;
	};

	const auto mask_with = [region, stride, &command](const BrightnessFit& mapping) {
		command.covered.fill(0);
		int foreign = 0;
		// A window or a dialog is drawn as a solid block, so the pixels that do
		// not belong to the picture form one long run inside a row. Another
		// picture scatters its mismatches all over the box instead.
		int row_longest_total = 0;
		for (int row = 0; row < Kao64Height; ++row) {
			const auto* line = region + static_cast<size_t>(row) * stride;
			const auto* ref  = command.pixels.data() +
			                  static_cast<size_t>(row) * Kao64Width;
			auto* marks = command.covered.data() +
			              static_cast<size_t>(row) * Kao64Width;
			int run = 0, longest = 0;
			int row_foreign = 0, first = -1, last = -1;
			for (int col = 0; col < Kao64Width; ++col) {
				if (pixel_deviation(ref[col], line[col], mapping) >
				    KaoForeignPixelTolerance) {
					marks[col] = 1;
					++foreign;
					++run;
					++row_foreign;
					if (first < 0) {
						first = col;
					}
					last = col;
					if (run > longest) {
						longest = run;
					}
				} else {
					run = 0;
				}
			}
			// A dialog or a text panel has gaps in its own block: its blank paper
			// can be the very same colour as the face behind it, and the artwork
			// would then be painted over the panel at exactly those spots. Inside
			// a row that is taken up by such a block by a quarter or more,
			// everything between its first and last foreign pixel is left to the
			// game as well.
			if (row_foreign * 4 >= Kao64Width) {
				for (int col = first; col <= last; ++col) {
					marks[col] = 1;
				}
			}
			row_longest_total += longest;
		}
		command.overlay_like =
		        foreign > 0 &&
		        row_longest_total * 100 >= foreign * KaoOverlayRunRatio;
		return foreign;
	};

	// The mask is always measured with the identity first. Without a fade the
	// picture is stored exactly as it is drawn, so every pixel that differs is
	// genuinely something else. Fitting unconditionally is what used to break
	// dialogs: a large uniform block - a dialog, a window - collapses the whole
	// fit onto its own colour (gain near zero), the portrait becomes the
	// "foreign" part, and the artwork ends up painted exactly over the dialog.
	BrightnessFit fit = {};
	if (screen_fading) {
		// The whole screen is being rescaled, so the mapping is the fade itself.
		fit = solve_brightness();
		// A dialog can sit on the box during a fade too, and it would collapse
		// the mapping. A real fade never crushes the picture to a fraction of
		// itself in one frame, so the last good mapping is kept instead.
		if (fit[0].gain < 0.25 && fit[1].gain < 0.25 && fit[2].gain < 0.25) {
			for (auto channel = 0; channel < 3; ++channel) {
				fit[channel].gain =
				        static_cast<double>(command.fade_gain[channel]);
				fit[channel].offset =
				        static_cast<double>(command.fade_offset[channel]);
			}
		}
	}

	int foreign = mask_with(fit);

	if (!screen_fading &&
	    foreign * 10 >= Kao64Width * Kao64Height * 9) {
		// Nothing of the stored pixels matches, which a dialog cannot cause - it
		// never takes the whole box. The pixels are then a copy of the picture
		// taken while the game was still drawing it, so they are at another
		// brightness. A mapping that keeps the picture's contrast and explains
		// most of the box proves it is the very same picture.
		const auto alternative = solve_brightness();
		if (alternative[0].gain >= 0.5 && alternative[1].gain >= 0.5 &&
		    alternative[2].gain >= 0.5) {
			const int alternative_foreign = mask_with(alternative);
			if (alternative_foreign * 4 < foreign * 3) {
				fit     = alternative;
				foreign = alternative_foreign;
			} else {
				mask_with(fit);
			}
		}
	}

	// A panel painted over the picture leaves the rest of the box exactly as it
	// was, so every pair of neighbouring pixels outside the mask still relates
	// the way it did in the stored picture. A different picture leaves nothing
	// intact: the pixels that happen to match are scattered all over the box and
	// the pairs around them no longer relate the same way. That is what tells a
	// window sitting on the portrait apart from another portrait, so the box may
	// be drawn with the mask in the first case and must be dropped in the second.
	int free_pairs   = 0;
	int intact_pairs = 0;
	int bit          = 0;
	for (int row = 0; row < Kao64Height; ++row) {
		const auto* marks = command.covered.data() +
		                    static_cast<size_t>(row) * Kao64Width;
		for (int col = 0; col < Kao64Width - 1; ++col, ++bit) {
			if (marks[col] != 0 || marks[col + 1] != 0) {
				continue;
			}
			++free_pairs;
			const auto bit_mask = static_cast<uint8_t>(0x80u >> (bit & 7));
			if (((command.reference[bit >> 3] ^ current[bit >> 3]) & bit_mask) ==
			    0) {
				++intact_pairs;
			}
		}
	}
	for (int row = 0; row < Kao64Height - 1; ++row) {
		const auto* marks = command.covered.data() +
		                    static_cast<size_t>(row) * Kao64Width;
		const auto* below = marks + Kao64Width;
		for (int col = 0; col < Kao64Width; ++col, ++bit) {
			if (marks[col] != 0 || below[col] != 0) {
				continue;
			}
			++free_pairs;
			const auto bit_mask = static_cast<uint8_t>(0x80u >> (bit & 7));
			if (((command.reference[bit >> 3] ^ current[bit >> 3]) & bit_mask) ==
			    0) {
				++intact_pairs;
			}
		}
	}
	const bool panel_on_intact_picture =
	        free_pairs >= Kao64Width * 4 && intact_pairs * 10 >= free_pairs * 9;
	if (panel_on_intact_picture) {
		command.overlay_like = true;
	}

	// Remembered so a fade can be applied to the high resolution artwork as
	// well, instead of leaving it lit while the rest of the screen dims.
	for (auto channel = 0; channel < 3; ++channel) {
		command.fade_gain[channel]   = static_cast<float>(fit[channel].gain);
		command.fade_offset[channel] = static_cast<float>(fit[channel].offset);
	}
	return foreign;
}

int count_relation_differences(const std::array<uint8_t, KaoRelationBytes>& a,
                               const std::array<uint8_t, KaoRelationBytes>& b)
{
	int differences = 0;
	for (size_t i = 0; i < a.size(); ++i) {
		for (auto diff = static_cast<uint8_t>(a[i] ^ b[i]); diff != 0;
		     diff &= static_cast<uint8_t>(diff - 1)) {
			++differences;
		}
	}
	return differences;
}

void build_relation_bits(const uint32_t* region, const int stride,
                         std::array<uint8_t, KaoRelationBytes>& bits)
{
	bits.fill(0);
	int bit = 0;
	for (int row = 0; row < Kao64Height; ++row) {
		const auto* line = region + static_cast<size_t>(row) * stride;
		for (int col = 0; col < Kao64Width - 1; ++col, ++bit) {
			if (line[col] == line[col + 1]) {
				bits[bit >> 3] |= static_cast<uint8_t>(0x80u >> (bit & 7));
			}
		}
	}
	for (int row = 0; row < Kao64Height - 1; ++row) {
		const auto* line  = region + static_cast<size_t>(row) * stride;
		const auto* below = line + stride;
		for (int col = 0; col < Kao64Width; ++col, ++bit) {
			if (line[col] == below[col]) {
				bits[bit >> 3] |= static_cast<uint8_t>(0x80u >> (bit & 7));
			}
		}
	}
}

int count_relation_structure(const std::array<uint8_t, KaoRelationBytes>& bits)
{
	int set_bits = 0;
	for (const auto byte : bits) {
		for (auto value = byte; value != 0; value &= static_cast<uint8_t>(value - 1)) {
			++set_bits;
		}
	}
	return KaoRelationBits - set_bits;
}

// Hands back every pixel that belongs to a panel painted over the box - the
// character information window and its "yes/no" buttons, for instance. Such a
// panel is one flat colour that runs far past the box, so a stretch of a single
// colour crossing the left or the right edge names it without knowing where the
// game put it. Everything between the outermost of those stretches in a row is
// handed back as well, because the labels and the buttons inside a panel break
// the paper into pieces that no longer leave the box on their own.
//
// The colour of a portrait never runs past the box: the picture ends with the
// box. A colour that does is therefore a panel, and the mouse pointer, which is
// small and keeps every stretch inside the box, leaves the test untouched.
int mark_panel_pixels(const uint32_t* region, const int stride, const int box_x,
                      DrawCommand& command)
{
	const int left  = std::min(box_x, KaoPanelProbe);
	const int right = std::min(stride - (box_x + Kao64Width), KaoPanelProbe);
	if (left <= 0 && right <= 0) {
		return 0;
	}

	const int from = -left;
	const int to   = (Kao64Width - 1) + right;

	int marked = 0;
	for (int row = 0; row < Kao64Height; ++row) {
		const auto* line = region + static_cast<size_t>(row) * stride;
		auto* marks      = command.covered.data() +
		              static_cast<size_t>(row) * Kao64Width;

		int first = Kao64Width;
		int last  = -1;
		int start = from;
		for (int col = from + 1; col <= to + 1; ++col) {
			if (col <= to && line[col] == line[start]) {
				continue;
			}
			const int run_begin = start;
			const int run_end   = col - 1;
			start               = col;

			// The stretch has to touch the box at all ...
			if (run_end < 0 || run_begin >= Kao64Width) {
				continue;
			}
			// ... and it has to leave it on one side to be a panel.
			if (run_begin > -KaoPanelReach &&
			    run_end < (Kao64Width - 1) + KaoPanelReach) {
				continue;
			}
			first = std::min(first, run_begin);
			last  = std::max(last, run_end);
		}
		if (last < 0) {
			continue;
		}
		for (int col = std::max(first, 0); col <= std::min(last, Kao64Width - 1);
		     ++col) {
			if (marks[col] == 0) {
				marks[col] = 1;
				++marked;
			}
		}
	}
	return marked;
}

// The small confirmation box the game drops next to the pointer. Its paper is
// the very colour of the picture in places, so the pixel test lets those spots
// through and the artwork is painted over the box there. What still gives the
// box away is that the paper is a single colour over a long stretch, while the
// stored picture has texture in exactly those pixels: a flat part of the
// portrait itself reproduces the stored colours, because it is the same
// picture, and is therefore never marked.
int mark_flat_panel_pixels(const uint32_t* region, const int stride,
                           DrawCommand& command)
{
	if (!command.pixels_valid) {
		return 0;
	}

	std::array<uint8_t, Kao64Width * Kao64Height> candidate = {};
	int candidate_total                                     = 0;

	for (int row = 0; row < Kao64Height; ++row) {
		const auto* line = region + static_cast<size_t>(row) * stride;
		const auto* ref  = command.pixels.data() +
		                  static_cast<size_t>(row) * Kao64Width;
		auto* marks = candidate.data() + static_cast<size_t>(row) * Kao64Width;

		int start = 0;
		for (int col = 1; col <= Kao64Width; ++col) {
			if (col < Kao64Width && line[col] == line[start]) {
				continue;
			}
			const int length = col - start;
			if (length >= KaoFlatPanelRun) {
				int differing = 0;
				for (int index = start; index < col; ++index) {
					if (ref[index] != line[start]) {
						++differing;
					}
				}
				// Half of the stored pixels have to disagree with the flat
				// stretch: the paper is new, the picture underneath was not
				// flat there.
				if (differing * 2 >= length) {
					for (int index = start; index < col; ++index) {
						marks[index] = 1;
						++candidate_total;
					}
				}
			}
			start = col;
		}
	}

	// A handful of coincidental pixels is not a box.
	if (candidate_total < KaoFlatPanelMinArea) {
		return 0;
	}

	int marked = 0;
	for (int index = 0; index < Kao64Width * Kao64Height; ++index) {
		if (candidate[index] != 0 && command.covered[index] == 0) {
			command.covered[index] = 1;
			++marked;
		}
	}
	return marked;
}

// Pixels that the game painted over since the box last held the untouched
// picture, measured on the equality pattern instead of on the colours. A fade,
// a dither and a plain redraw change the colours but keep every pair of
// neighbouring pixels in the same relation, so the pattern still names the
// portrait; whatever is drawn on top breaks it, and both pixels of a broken pair
// are handed back to the game.
int mark_changed_pixels(const uint32_t* region, const int stride,
                        const std::array<uint8_t, KaoRelationBytes>& reference,
                        const std::array<uint8_t, KaoRelationBytes>& current,
                        DrawCommand& command)
{
	command.covered.fill(0);
	command.overlay_like = false;

	int bit = 0;
	int changed_bits = 0;
	for (int row = 0; row < Kao64Height; ++row) {
		auto* marks = command.covered.data() +
		              static_cast<size_t>(row) * Kao64Width;
		for (int col = 0; col < Kao64Width - 1; ++col, ++bit) {
			const auto bit_mask = static_cast<uint8_t>(0x80u >> (bit & 7));
			if ((reference[bit >> 3] ^ current[bit >> 3]) & bit_mask) {
				marks[col]     = 1;
				marks[col + 1] = 1;
				++changed_bits;
			}
		}
	}
	for (int row = 0; row < Kao64Height - 1; ++row) {
		auto* marks = command.covered.data() +
		              static_cast<size_t>(row) * Kao64Width;
		auto* below = marks + Kao64Width;
		for (int col = 0; col < Kao64Width; ++col, ++bit) {
			const auto bit_mask = static_cast<uint8_t>(0x80u >> (bit & 7));
			if ((reference[bit >> 3] ^ current[bit >> 3]) & bit_mask) {
				marks[col] = 1;
				below[col] = 1;
				++changed_bits;
			}
		}
	}

	// A pointer drawn with an exclusive-or mask keeps every pair of neighbouring
	// pixels in the same relation (a^c == b^c whenever a == b), so the test above
	// only outlines it while its inside stays hidden. A dialog that happens to sit
	// on a flat part of the picture - the frame of a portrait, for instance -
	// hides the very same way. The stored pixels name the difference directly, so
	// every pixel whose colour no longer matches them is handed back as well.
	const std::array<ChannelFit, 3> identity = {};
	std::array<uint8_t, Kao64Width * Kao64Height> foreign = {};
	int foreign_total = 0;
	if (command.pixels_valid) {
		for (int row = 0; row < Kao64Height; ++row) {
			auto* flags      = foreign.data() + static_cast<size_t>(row) * Kao64Width;
			const auto* line = region + static_cast<size_t>(row) * stride;
			const auto* ref  = command.pixels.data() +
			                   static_cast<size_t>(row) * Kao64Width;
			for (int col = 0; col < Kao64Width; ++col) {
				flags[col] = pixel_deviation(ref[col], line[col], identity) >
				                     KaoForeignPixelTolerance
				                     ? 1
				                     : 0;
				foreign_total += flags[col];
			}
		}
	}
	// The stored pixels can be a copy of this very picture taken while the screen
	// was still fading in: the shapes agree - the pattern test above found almost
	// nothing - while the colours are off by a constant factor, so the pixel test
	// would flag most of the box. Such a copy names nothing that was painted on
	// top, and it can never be renewed the usual way that requires a perfect
	// match, so the portrait would stay half low resolution for good. It is
	// therefore replaced by the pixels of this frame instead of masking them.
	const bool stale_dimmed_copy =
	        foreign_total * 3 >= Kao64Width * Kao64Height &&
	        changed_bits * 50 <= KaoRelationBits;
	if (stale_dimmed_copy) {
		capture_box_pixels(region, stride, command);
		command.covered.fill(0);
		command.overlay_like = false;
		return 0;
	}
	// A stored picture that no longer matches the box at all (it was taken while
	// the screen was still dark) says nothing here, so it is ignored instead of
	// masking the whole box. Such a stale reference differs in *every* pixel
	// while the equality pattern it was built from is still practically intact;
	// a panel, a window or another picture breaks the pattern as well. The
	// "yes/no" box covers only part of the portrait and leaves the pattern
	// around it in place, so it must not be mistaken for a stale reference.
	const bool reference_unusable =
	        foreign_total * 20 >= Kao64Width * Kao64Height * 19 &&
	        changed_bits * 2 <= KaoRelationBits;
	if (foreign_total > 0 && !reference_unusable) {
		for (int index = 0; index < Kao64Width * Kao64Height; ++index) {
			if (foreign[index] != 0) {
				command.covered[index] = 1;
			}
		}
	}
	// A panel painted over the box is recognised by its own shape, so it stays
	// on top of the artwork even where its blank paper happens to carry the very
	// colour of the picture underneath.
	mark_panel_pixels(region, stride, command.x, command);
	mark_flat_panel_pixels(region, stride, command);

	int covered = 0;
	for (int row = 0; row < Kao64Height; ++row) {
		auto* marks = command.covered.data() +
		              static_cast<size_t>(row) * Kao64Width;
		const auto* line = region + static_cast<size_t>(row) * stride;
		// A broken pair only outlines what was painted on top. The inside of a
		// panel, on the other hand, carries no outline of its own because the
		// picture under it can match there. A stretch of one single colour is
		// therefore handed over as well: the artwork looks exactly the same
		// there, so nothing is lost, while the inside of a dialog or a window is
		// covered instead of being painted over.
		int gap_start = -1;
		bool gap_flat = true;
		for (int col = 0; col <= Kao64Width; ++col) {
			if (col < Kao64Width && marks[col] == 0) {
				if (gap_start < 0) {
					gap_start = col;
					gap_flat  = true;
				} else if (line[col] != line[gap_start]) {
					gap_flat = false;
				}
				continue;
			}
			if (gap_start >= 0) {
				// Only a stretch between two marked pixels belongs to something
				// painted on top. A flat run that reaches the border of the box is
				// just a flat part of the picture and must not be masked.
				if (gap_flat && gap_start > 0 && col < Kao64Width) {
					for (int fill = gap_start; fill < col; ++fill) {
						marks[fill] = 1;
					}
				}
				gap_start = -1;
			}
		}
		for (int col = 0; col < Kao64Width; ++col) {
			covered += marks[col];
		}
	}
	command.overlay_like = covered * 2 > Kao64Width * Kao64Height;
	return covered;
}

// Same rule as the text cells: nothing about the portrait is decided once and
// remembered forever. Every composited frame re-reads the box and says whether
// the HQX portrait may be drawn over it *this frame*. A box that shows other
// artwork is skipped, never deleted, so a later redraw of the same portrait
// brings it back on its own.
//
// This is the algorithm for every portrait box of the game itself: the
// character window, a dialog, a menu. The six fixed boxes of the character
// selection screen are handled by `scene_box_shows_portrait` instead, and this
// function never looks at that screen's state, so the two algorithms cannot
// influence each other.
bool dialog_box_shows_portrait(DrawCommand& command, const uint32_t* source,
                               const int source_width, const int source_height)
{
	if (source_width != VgaWidth || source_height != VgaHeight) {
		return false;
	}

	const auto* region = kao_box_origin(command, source, source_width);

	std::array<uint8_t, KaoRelationBytes> current = {};
	build_relation_bits(region, source_width, current);

	// The reference has to be the finished picture, never a frame in the middle
	// of the window being drawn. So the box is watched until its pattern
	// repeats, and only then frozen.
	if (!command.locked) {
		const bool unchanged = command.stable > 0 && current == command.reference;
		if (unchanged) {
			if (command.stable < 0xff) {
				++command.stable;
			}
			// A window, a dialog or a half drawn portrait differs from the frame
			// before it, so the pattern is simply re-settled until the picture
			// really repeats.
			if (command.stable >= KaoLockStableFrames &&
			    count_relation_structure(current) >= KaoMinRelationStructure) {
				command.locked = true;
				capture_box_pixels(region, source_width, command);
				return true;
			}
		} else {
			command.reference = current;
			command.stable    = 1;
		}

		// The portrait of a window is already complete in the frame its command
		// appears, so drawing it only after the pattern repeated leaves the low
		// resolution face on screen for a few frames - the flash that can be seen
		// when a dialog is opened for the first time. It is drawn at once instead,
		// but only while it plainly is a finished portrait and nothing can be
		// sitting on top of it: the screen is not fading and the box carries the
		// structure of a face instead of a flat panel. The box is not frozen here,
		// so a transient frame can never become
		// the reference; the locking rule above still decides that.
		const auto structure = count_relation_structure(current);
		if (!screen_fading && structure >= KaoDialogPreviewMinStructure) {
			command.covered.fill(0);
			command.matched_last = true;
			return true;
		}

		if (command.unsettled < KaoSettleGiveUpFrames) {
			++command.unsettled;
			return false;
		}
		// Never repeats itself: fall back to drawing it unconditionally.
		if (!command.reported) {
			command.reported = true;
		}
		return true;
	}

	const auto change = compare_relation_bits(command.reference, current);
	const int reference_structure = count_relation_structure(command.reference);
	const int current_structure   = count_relation_structure(current);

	// A window, a label or the pointer may be drawn over the picture. Those
	// pixels are already flagged, and drawing the portrait without them keeps
	// the box in high resolution instead of dropping it for the whole scene.
	int foreign_pixels  = mark_foreign_pixels(region, source_width, current, command);

	int matching_pixels = (Kao64Width * Kao64Height) - foreign_pixels;

	// A window, a dialog and the pointer are solid blocks, so their pixels form
	// long runs inside a row. Pixels that disagree here and there while the
	// pattern of the picture itself stays the same are brightness noise instead:
	// a dithered fade or the very same artwork redrawn. Cutting those out would
	// leave the low resolution face showing through the high resolution one, so
	// the portrait is drawn whole and the stored pixels are taken anew.
	const bool structure_similar =
	        std::abs(current_structure - reference_structure) * 10 <=
	        reference_structure;
	if (!screen_fading && !command.overlay_like &&
	    change.total() <= KaoRelationTolerance && structure_similar &&
	    matching_pixels < KaoMinCleanMatchingPixels) {
		capture_box_pixels(region, source_width, command);
		command.covered.fill(0);
		foreign_pixels  = 0;
		matching_pixels = Kao64Width * Kao64Height;
	}

	const int min_matching = command.overlay_like ? KaoMinOverlayMatchingPixels
	                                              : KaoMinCleanMatchingPixels;

	// While the whole screen fades out, the box fades with it. The stored pixels
	// are fitted to the current frame, so a fit that darkens them proves the
	// picture is still there, only dimmed. Drawing it with the very same gain
	// keeps the portrait in step with the rest of the screen instead of leaving
	// it lit and then making it pop out.
	bool box_dimming = false;
	for (auto channel = 0; channel < 3; ++channel) {
		if (command.fade_gain[channel] < 0.995f) {
			box_dimming = true;
		}
	}
	const bool fade_drawing = screen_fading && box_dimming &&
	                          change.different_to_equal == 0 &&
	                          matching_pixels >= KaoMinFittedMatchingPixels;
	if (fade_drawing) {
		command.matched_last = true;
		return true;
	}

	if (change.total() > KaoRelationTolerance) {
		// The fade finished while the box was locked: the picture now holds more
		// detail than the dim frame that was frozen. Following it keeps the
		// portrait on screen instead of dropping it.
		//
		// A fade brightens the box pixel by pixel, so two neighbouring pixels
		// that differed keep differing and further pairs start to differ: the
		// picture only gains detail. `equal_to_different` counts the pairs that
		// went the other way, so a zero there proves nothing was painted over
		// the picture. The pixel comparison cannot be trusted meanwhile (the
		// dim frame is not a linear scale of the finished one), so this is the
		// one case where the stored pixels are followed without asking them.
		// The whole screen has to be fading for that: a dialog adds detail too.
		const bool fade_finishing = screen_fading &&
		                            change.equal_to_different == 0;

		if (current_structure > reference_structure &&
		    (fade_finishing || foreign_pixels <= KaoMaxForeignPixels) &&
		    command.updates < KaoMaxReferenceUpdates) {
			++command.updates;
			command.matched_last = true;
			command.masked_last  = false;
			command.reference    = current;
			capture_box_pixels(region, source_width, command);
			if (fade_finishing && foreign_pixels > 0) {
				// The old pixels were too dim to tell a window from the fade, so
				// the flags they produced are not trustworthy. The detail test
				// already proved the picture is intact, draw all of it.
				command.covered.fill(0);
			}
			return true;
		}
		// The picture is no longer there. Flat areas of another screen, a dimmed
		// scene or a cleared box coincide with flat areas of the picture by the
		// thousand, so the pattern has to stay about as rich as the stored one
		// before the pixels are trusted at all.
		const auto min_structure = std::max(reference_structure / 2,
		                                    KaoMinRelationStructure);
		if (current_structure < min_structure ||
		    matching_pixels < min_matching) {
			if (command.matched_last) {
				command.matched_last = false;
			}
			return false;
		}
	} else if (matching_pixels < min_matching) {
		// The pattern still looks like the picture, yet the stored pixels no
		// longer match it. That is what a reference taken during a fade looks
		// like: the geometry is identical, only the colours are not. Such a box
		// takes a fresh reference instead of dropping the portrait for the whole
		// scene. Anything drawn over the box changes the pattern far more, so a
		// dialog or a label can never trigger this.
		if (!screen_fading && change.total() <= KaoStaleReferenceTolerance &&
		    command.relocks < KaoMaxRelocks) {
			++command.relocks;
			command.locked       = false;
			command.stable       = 0;
			command.unsettled    = 0;
			command.updates      = 0;
			command.pixels_valid = false;
			command.covered.fill(0);
			command.reference = current;
			return false;
		}
		// The pattern still looks like the picture, yet most of it is gone: the
		// box cannot be trusted, and drawing would leave artwork behind.
		if (command.matched_last) {
			command.matched_last = false;
		}
		return false;
	}

	// The stored pixels are only refreshed from a box that repeats the stored
	// pattern exactly and holds nothing but the picture, never from one that is
	// still changing.
	if (change.total() == 0 && foreign_pixels == 0) {
		capture_box_pixels(region, source_width, command);
	}

	if (foreign_pixels == 0) {
		if (command.masked_last) {
			command.masked_last = false;
		}
	} else if (!command.masked_last) {
		command.masked_last = true;
	}

	if (!command.matched_last) {
		command.matched_last = true;
	}
	return true;
}

// The character selection screen is the only screen that shows six portraits at
// once, always at the same places. That makes a rule of its own possible: a box
// is drawn as long as the *screen* is recognised, not as long as the box alone
// is intact, and only what was really painted over the picture is masked out.
//
// This function is the whole algorithm for those six boxes. It takes every
// decision on its own and shares no flag, threshold or state with
// `dialog_box_shows_portrait`, so the two algorithms can be changed without the
// one ever affecting the other.
bool scene_box_shows_portrait(DrawCommand& command, const uint32_t* source,
                              const int source_width, const int source_height)
{
	if (source_width != VgaWidth || source_height != VgaHeight) {
		return false;
	}

	const auto* region = kao_box_origin(command, source, source_width);

	std::array<uint8_t, KaoRelationBytes> current = {};
	build_relation_bits(region, source_width, current);

	// The box has to hold the finished picture before it may be frozen.
	if (!command.locked) {
		const bool unchanged = command.stable > 0 && current == command.reference;
		if (unchanged) {
			if (command.stable < 0xff) {
				++command.stable;
			}
			if (command.stable >= KaoLockStableFrames &&
			    count_relation_structure(current) >= KaoMinRelationStructure) {
				command.locked = true;
				capture_box_pixels(region, source_width, command);
				return true;
			}
		} else {
			command.reference = current;
			command.stable    = 1;
		}

		// A box that never repeats itself can not be verified frame by frame. It
		// is given up on after a while and drawn unconditionally again.
		if (command.unsettled < KaoSettleGiveUpFrames) {
			++command.unsettled;
			return false;
		}
		// Never repeats itself: fall back to drawing it unconditionally.
		if (!command.reported) {
			command.reported = true;
		}
		return true;
	}

	// The screen is not recognised as the character selection screen any more.
	// The box is then followed by the generic rule, which is what it did before
	// the scene was recognised and what keeps a portrait from being left behind
	// on the next screen.
	if (!portrait_scene_active) {
		return dialog_box_shows_portrait(command, source, source_width,
		                                 source_height);
	}

	const auto change = compare_relation_bits(command.reference, current);
	const int reference_structure = count_relation_structure(command.reference);
	const int current_structure   = count_relation_structure(current);

	// A box can be locked half way through the fade-in, and then the frozen
	// pattern holds far less detail than the finished portrait. Measured
	// against such a pattern the whole box counts as changed and would never
	// be drawn again. A fade adds detail - a handful of pairs can also be lost
	// to the dithering of the dimmed screen -, while a dialog, a label or a
	// window flattens the picture under it and loses far more. So a richer
	// pattern that kept almost all of its detail is the finished picture, and
	// it replaces the old one instead of hiding the box.
	const bool detail_gained =
	        !screen_fading &&
	        change.total() > KaoRelationTolerance &&
	        change.equal_to_different * 10 <= change.total() &&
	        current_structure > reference_structure &&
	        command.updates < KaoMaxReferenceUpdates;
	if (detail_gained) {
		++command.updates;
		command.reference = current;
		capture_box_pixels(region, source_width, command);
		command.covered.fill(0);
		if (composite_count % 60 == 0) {
		}
		command.matched_last = true;
		return true;
	}

	// The reference can be taken while the game is still fading its screen in.
	// The pattern survives such a fade, but the stored colours stay dark, and
	// then every pixel of the box looks like something painted on top. As soon
	// as the box repeats the stored pattern and nothing is drawn over it, the
	// very pixels are taken once more.
	if (!screen_fading && command.pixels_valid && change.total() == 0) {
		capture_box_pixels(region, source_width, command);
	}

	// What is left to protect is only what was really painted over the picture.
	// It is measured on the pattern, not on the colours: brightness, dithering
	// and a redraw leave the pattern of the portrait intact, so the portrait is
	// drawn whole even though its pixels look different from the stored ones,
	// while a dialog or the pointer breaks the pattern exactly where it sits.
	int covered_pixels = 0;
	if (screen_fading) {
		// The whole screen is rescaled. The pixels are still the picture, so
		// nothing is masked; the fit only keeps the artwork dimming with the
		// rest of the screen instead of staying lit.
		mark_foreign_pixels(region, source_width, current, command);
		command.covered.fill(0);
	} else {
		covered_pixels = mark_changed_pixels(region, source_width,
		                                     command.reference, current,
		                                     command);
	}

	if (composite_count % 120 == 0) {
	}
	command.matched_last = true;
	return true;
}

uint8_t blend_channel(const uint8_t src, const uint8_t dst, const uint8_t alpha)
{
	return static_cast<uint8_t>((src * alpha + dst * (255 - alpha) + 127) / 255);
}

// The name entry screen loads 2.PAT instead of 1.PAT. The game reads it with a
// different file handle, so none of those glyphs ever reach the 1.PAT index;
// they are read from disk here instead, once, and indexed by their bitmap.
bool load_font2_font()
{
	if (font2_loaded) {
		return !font2_index.empty();
	}
	font2_loaded = true;

	const std::filesystem::path candidates[] = {
	        assets_root.parent_path().parent_path() / "sea2" / "2.PAT",
	        assets_root / "2.PAT",
	        std::filesystem::path("2.PAT"),
	};
	std::vector<uint8_t> data = {};
	for (const auto& candidate : candidates) {
		std::ifstream file(candidate, std::ios::binary);
		if (!file) {
			continue;
		}
		data.assign(std::istreambuf_iterator<char>(file),
		            std::istreambuf_iterator<char>());
		if (!data.empty()) {
			LOG_MSG("SEA2HD: Loaded 2.PAT font from %s (%u bytes)",
			        candidate.string().c_str(),
			        static_cast<unsigned>(data.size()));
			break;
		}
	}
	if (data.empty()) {
		LOG_WARNING("SEA2HD: 2.PAT not found; name entry glyphs stay as they are");
		return false;
	}

	constexpr size_t SectorSize      = 512;
	constexpr size_t GlyphsPerSector = 18;
	constexpr size_t GlyphRecordSize = 28;
	font2_masks.assign(Font2RecordCount, GlyphMask{});
	for (int record = 0; record < Font2RecordCount; ++record) {
		const auto offset = static_cast<size_t>(record / GlyphsPerSector) * SectorSize +
		                    static_cast<size_t>(record % GlyphsPerSector) *
		                            GlyphRecordSize;
		if (offset + GlyphRecordSize > data.size()) {
			break;
		}
		GlyphMask mask = {};
		std::memcpy(mask.data(), data.data() + offset, GlyphRecordSize);
		bool blank = true;
		for (const auto byte : mask) {
			if (byte != 0) {
				blank = false;
				break;
			}
		}
		if (blank) {
			continue;
		}
		font2_masks[record] = mask;
		font2_index.emplace(mask, static_cast<uint16_t>(Font2RecordBase + record));
	}
	return !font2_index.empty();
}

// A baked 2.PAT block holds real 50px outlines for the Big5 level-2 characters
// the name entry screen draws from, which the enlarged 16x14 bitmaps can never
// reach. The tile grid starts at Font2FirstAtlasTile and is blitted below the
// rows the 1.PAT atlas provides.
bool load_font2_atlas()
{
	const auto path        = resolve_asset("font2_atlas.png");
	const auto path_string = path.string();

	auto* loaded = IMG_Load(path_string.c_str());
	if (!loaded) {
		return false;
	}
	auto* converted = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
	SDL_FreeSurface(loaded);
	if (!converted) {
		return false;
	}

	const int rows =
	        (Font2RecordCount + GlyphAtlasColumns - 1) / GlyphAtlasColumns;
	if (converted->w != GlyphAtlasColumns * GlyphTileWidth ||
	    converted->h < rows * GlyphTileHeight) {
		LOG_WARNING("SEA2HD: 2.PAT atlas has invalid dimensions %dx%d",
		            converted->w, converted->h);
		SDL_FreeSurface(converted);
		return false;
	}
	if (SDL_LockSurface(converted) != 0) {
		SDL_FreeSurface(converted);
		return false;
	}

	const int base_y =
	        (Font2FirstAtlasTile / GlyphAtlasColumns) * GlyphTileHeight;
	for (int y = 0; y < rows * GlyphTileHeight; ++y) {
		const auto* src = static_cast<const uint8_t*>(converted->pixels) +
		                  static_cast<size_t>(y) * converted->pitch;
		auto* dst = glyph_atlas.alpha.data() +
		            static_cast<size_t>(base_y + y) * glyph_atlas.width;
		for (int x = 0; x < converted->w; ++x) {
			dst[x] = src[x * 4 + 0];
		}
	}
	SDL_UnlockSurface(converted);
	SDL_FreeSurface(converted);

	for (int record = 0; record < Font2RecordCount; ++record) {
		const int tile = Font2FirstAtlasTile + record;
		const int tx   = (tile % GlyphAtlasColumns) * GlyphTileWidth;
		const int ty   = (tile / GlyphAtlasColumns) * GlyphTileHeight;
		uint32_t ink   = 0;
		for (int y = 0; y < GlyphTileHeight && ink < 32; ++y) {
			const auto* row = glyph_atlas.alpha.data() +
			                  static_cast<size_t>(ty + y) * glyph_atlas.width + tx;
			for (int x = 0; x < GlyphTileWidth; ++x) {
				ink += row[x];
			}
		}
		glyph_atlas.available[tile] = ink >= 32;
	}
	LOG_MSG("SEA2HD: Loaded 2.PAT HD atlas (%d tiles)", Font2RecordCount);
	return true;
}

// Fills the 2.PAT block of the atlas. The baked block is preferred; without it
// the bitmaps, which are already 16x14 like 1.PAT, are enlarged to 64x56 with
// one 1-2-1 pass in each direction so the strokes are not hard 4x4 blocks.
void build_font2_tiles()
{
	// The bitmaps are always indexed so the blitter can identify a cell that
	// was never announced, whether or not the baked atlas is used.
	if (!load_font2_font()) {
		return;
	}
	if (load_font2_atlas()) {
		return;
	}
	std::array<uint8_t, GlyphTileWidth * GlyphTileHeight> raw = {};
	std::array<uint8_t, GlyphTileWidth * GlyphTileHeight> tmp = {};
	for (int record = 0; record < Font2RecordCount; ++record) {
		const auto& mask = font2_masks[record];
		bool blank       = true;
		for (const auto byte : mask) {
			if (byte != 0) {
				blank = false;
				break;
			}
		}
		if (blank) {
			continue;
		}
		const int tile = Font2FirstAtlasTile + record;
		glyph_atlas.available[tile] = 1;
		for (int y = 0; y < TextGlyphHeight; ++y) {
			for (int x = 0; x < TextGlyphWidth; ++x) {
				const bool on = ((mask[y * 2 + (x >> 3)] >> (7 - (x & 7))) & 1) != 0;
				const uint8_t value = on ? 0xff : 0;
				for (int dy = 0; dy < HdScale; ++dy) {
					auto* row = raw.data() +
					            static_cast<size_t>(y * HdScale + dy) *
					                    GlyphTileWidth +
					            x * HdScale;
					for (int dx = 0; dx < HdScale; ++dx) {
						row[dx] = value;
					}
				}
			}
		}
		for (int y = 0; y < GlyphTileHeight; ++y) {
			const auto* src = raw.data() + static_cast<size_t>(y) * GlyphTileWidth;
			auto* dst       = tmp.data() + static_cast<size_t>(y) * GlyphTileWidth;
			for (int x = 0; x < GlyphTileWidth; ++x) {
				const int left  = src[x > 0 ? x - 1 : 0];
				const int right = src[x + 1 < GlyphTileWidth ? x + 1
				                                             : GlyphTileWidth - 1];
				dst[x] = static_cast<uint8_t>((left + 2 * src[x] + right + 2) / 4);
			}
		}
		const int tile_x = (tile % GlyphAtlasColumns) * GlyphTileWidth;
		const int tile_y = (tile / GlyphAtlasColumns) * GlyphTileHeight;
		for (int y = 0; y < GlyphTileHeight; ++y) {
			const auto* src = tmp.data() + static_cast<size_t>(y) * GlyphTileWidth;
			const auto* up  = tmp.data() +
			                 static_cast<size_t>(y > 0 ? y - 1 : 0) * GlyphTileWidth;
			const auto* down = tmp.data() +
			                   static_cast<size_t>(y + 1 < GlyphTileHeight ? y + 1
			                                                              : GlyphTileHeight - 1) *
			                           GlyphTileWidth;
			auto* dst = glyph_atlas.alpha.data() +
			            static_cast<size_t>(tile_y + y) * glyph_atlas.width + tile_x;
			for (int x = 0; x < GlyphTileWidth; ++x) {
				const int sum = up[x] + 2 * src[x] + down[x];
				dst[x]        = static_cast<uint8_t>((sum + 2) / 4);
			}
		}
	}
}

#pragma endregion

// ============================================================================
// 模块 3 · 字形与文字识别管线
// 字形图集索引、文字/数字格识别、被遮挡重识别、逐格绘制与指针守卫。
// ============================================================================
#pragma region Module 3 - Glyphs and text pipeline
const GlyphAtlas* get_glyph_atlas()
{
	if (glyph_atlas.state == AssetState::Loaded) {
		return &glyph_atlas;
	}
	if (glyph_atlas.state == AssetState::Missing) {
		return nullptr;
	}
	glyph_atlas.state = AssetState::Missing;

	const auto path        = resolve_asset("simplified_atlas.png");
	const auto path_string = path.string();

	auto* loaded = IMG_Load(path_string.c_str());
	if (!loaded) {
		LOG_WARNING("SEA2HD: Cannot load simplified atlas: %s", IMG_GetError());
		return nullptr;
	}

	auto* converted = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
	SDL_FreeSurface(loaded);
	if (!converted) {
		LOG_WARNING("SEA2HD: Cannot decode simplified atlas: %s", SDL_GetError());
		return nullptr;
	}

	const int required_rows =
	        (TotalAtlasTiles + GlyphAtlasColumns - 1) / GlyphAtlasColumns;
	if (converted->w != GlyphAtlasColumns * GlyphTileWidth ||
	    converted->h < required_rows * GlyphTileHeight) {
		LOG_WARNING("SEA2HD: Simplified atlas has invalid dimensions %dx%d "
		            "(need %d rows)",
		            converted->w, converted->h, required_rows);
		SDL_FreeSurface(converted);
		return nullptr;
	}

	if (SDL_LockSurface(converted) != 0) {
		LOG_WARNING("SEA2HD: Cannot lock simplified atlas: %s", SDL_GetError());
		SDL_FreeSurface(converted);
		return nullptr;
	}

	glyph_atlas.width  = converted->w;
	glyph_atlas.height = converted->h;
	glyph_atlas.alpha.resize(
	        static_cast<size_t>(glyph_atlas.width) * glyph_atlas.height);
	for (int y = 0; y < glyph_atlas.height; ++y) {
		const auto* src = static_cast<const uint8_t*>(converted->pixels) +
		                  static_cast<size_t>(y) * converted->pitch;
		auto* dst = glyph_atlas.alpha.data() +
		            static_cast<size_t>(y) * glyph_atlas.width;
		for (int x = 0; x < glyph_atlas.width; ++x) {
			dst[x] = src[x * 4 + 0];
		}
	}
	SDL_UnlockSurface(converted);
	SDL_FreeSurface(converted);

	glyph_atlas.available.assign(AllAtlasTiles, 0);
	for (size_t tile = 0; tile < static_cast<size_t>(TotalAtlasTiles); ++tile) {
		const auto tx = static_cast<int>(tile % GlyphAtlasColumns) * GlyphTileWidth;
		const auto ty = static_cast<int>(tile / GlyphAtlasColumns) * GlyphTileHeight;
		uint32_t ink = 0;
		for (int y = 0; y < GlyphTileHeight && ink < 32; ++y) {
			const auto* row = glyph_atlas.alpha.data() +
			                  static_cast<size_t>(ty + y) * glyph_atlas.width + tx;
			for (int x = 0; x < GlyphTileWidth; ++x) {
				ink += row[x];
			}
		}
		glyph_atlas.available[tile] = ink >= 32;
	}

	// The 2.PAT block continues below the rows the baked atlas provides, so the
	// coverage buffer is simply extended by zero rows and filled from the font
	// file. Rows are addressed with the unchanged atlas width.
	const int total_rows =
	        (AllAtlasTiles + GlyphAtlasColumns - 1) / GlyphAtlasColumns;
	glyph_atlas.height = total_rows * GlyphTileHeight;
	glyph_atlas.alpha.resize(static_cast<size_t>(glyph_atlas.width) *
	                         glyph_atlas.height);
	build_font2_tiles();

	glyph_atlas.state = AssetState::Loaded;
	LOG_MSG("SEA2HD: Loaded simplified atlas %dx%d", glyph_atlas.width,
	        glyph_atlas.height);
	return &glyph_atlas;
}

bool is_blank_glyph_bitmap(const uint8_t* bytes)
{
	for (int i = 0; i < TextGlyphBytes; ++i) {
		if (bytes[i] != 0) {
			return false;
		}
	}
	return true;
}

void index_glyph_bitmap(const uint16_t record, const uint8_t* bytes)
{
	if (record == 0) {
		return;
	}
	// A blank cell carries no identity; indexing it would make every empty
	// cell resolve to the same record.
	if (is_blank_glyph_bitmap(bytes)) {
		return;
	}

	GlyphMask mask = {};
	std::memcpy(mask.data(), bytes, TextGlyphBytes);
	record_masks[record] = mask;
	const auto result = glyph_index.emplace(mask, record);
	if (result.second) {
		++glyph_index_used;
	} else {
		// Same bitmap seen again; keep the newest record, which is the one
		// the renderer just loaded.
		result.first->second = record;
	}
}

uint16_t lookup_glyph_bitmap(const uint8_t* bytes)
{
	GlyphMask mask = {};
	std::memcpy(mask.data(), bytes, TextGlyphBytes);
	const auto it = glyph_index.find(mask);
	return it == glyph_index.end() ? 0 : it->second;
}

// The same lookup for the name entry font, returning a synthetic record number
// so the two banks can never be confused with each other.
uint16_t lookup_font2_bitmap(const uint8_t* bytes)
{
	GlyphMask mask = {};
	std::memcpy(mask.data(), bytes, TextGlyphBytes);
	const auto it = font2_index.find(mask);
	return it == font2_index.end() ? 0 : it->second;
}

// A cell read back from the framebuffer is named by whichever bank holds that
// exact bitmap. 1.PAT wins where both do, because its record already has a
// baked HD tile and the bitmap is the same shape either way.
uint16_t lookup_glyph_mask(const GlyphMask& mask)
{
	const auto it = glyph_index.find(mask);
	if (it != glyph_index.end()) {
		return it->second;
	}
	const auto it2 = font2_index.find(mask);
	return it2 == font2_index.end() ? 0 : it2->second;
}

void reset_glyph_index()
{
	glyph_index.clear();
	record_masks.clear();
	glyph_index_used  = 0;
	glyph_match_total = 0;
	glyph_miss_total  = 0;
}

// Registers one text cell. The glyph the renderer blitted here is remembered
// as well: a cell that the pointer covers keeps its simplified character from
// that piece of information alone.
void register_text_cell(const uint16_t x, const uint16_t y,
                        const uint16_t record, const GlyphMask& mask)
{
	if (x + TextGlyphWidth > VgaWidth) {
		return;
	}
	if (y + TextGlyphHeight > VgaHeight - ContentYOffset) {
		return;
	}
	for (auto& cell : text_cells) {
		if (cell.x == x && cell.y == y) {
			cell.order = blit_order;
			if (record != 0) {
				cell.known  = true;
				cell.record = record;
				cell.mask   = mask;
			}
			if (sea2_in_profile_band(x, y)) {
				sea2_trace_event("BANDREG upd x=%d y=%d rec=%u ch=%04x order=%u",
				                 x, y, static_cast<unsigned>(record),
				                 sea2_trace_record_char(record), blit_order);
			}
			return;
		}
	}
	if (text_cells.size() >= MaxTextCells) {
		text_cells.pop_front();
	}
	TextCell cell = {};
	cell.x        = x;
	cell.y        = y;
	cell.order    = blit_order;
	if (record != 0) {
		cell.known  = true;
		cell.record = record;
		cell.mask   = mask;
	}
	text_cells.push_back(cell);
	++glyph_match_total;
	frame_dirty = true;
	if (sea2_in_profile_band(x, y)) {
		sea2_trace_event("BANDREG new x=%d y=%d rec=%u ch=%04x order=%u",
		                 x, y, static_cast<unsigned>(record),
		                 sea2_trace_record_char(record), blit_order);
	}
}

void register_ascii_cell(const uint16_t x, const uint16_t y, const uint8_t digit)
{
	if (x + AsciiGlyphWidth > VgaWidth) {
		return;
	}
	if (y + AsciiGlyphHeight > VgaHeight - ContentYOffset) {
		return;
	}
	for (auto& cell : ascii_cells) {
		if (cell.x == x && cell.y == y) {
			cell.digit  = digit;
			cell.misses = 0;
			cell.order  = blit_order;
			cell.fresh  = 3;
			return;
		}
	}
	if (ascii_cells.size() >= MaxAsciiCells) {
		ascii_cells.pop_front();
	}
	AsciiCell cell = {};
	cell.x         = x;
	cell.y         = y;
	cell.digit     = digit;
	cell.order     = blit_order;
	cell.fresh     = 3;
	ascii_cells.push_back(cell);
	frame_dirty = true;
}

bool pointer_over_text_cell(const uint16_t x, const uint16_t y,
                            const int Margin = 8)
{
	uint16_t pointer_x = 0;
	uint16_t pointer_y = 0;
	if (!MOUSEDOS_GetCursorPosition(pointer_x, pointer_y)) {
		return false;
	}
	const int px = static_cast<int>(pointer_x);
	const int py = static_cast<int>(pointer_y);
	return px >= static_cast<int>(x) - Margin &&
	       px < static_cast<int>(x) + TextGlyphWidth + Margin &&
	       py >= static_cast<int>(y) + ContentYOffset - Margin &&
	       py < static_cast<int>(y) + ContentYOffset + TextGlyphHeight + Margin;
}

// Re-derives the glyph from the pixels currently on screen. Every distinct
// colour of the cell is tried as the ink; a candidate is accepted only when
// the resulting 224-bit mask indexes exactly one record. Requiring a unique
// record is what keeps portraits, icons and dither patterns from being
// mistaken for text, and it makes the highlight (XOR) colours harmless.
bool identify_text_cell(const uint32_t* source, const int source_width,
                        const uint16_t x, const uint16_t y, uint16_t& record,
                        uint32_t& background, uint32_t& ink,
                        GlyphMask* cell_mask = nullptr,
                        int* fail_reason = nullptr, int* fail_colors = nullptr)
{
	constexpr int CellPixels = TextGlyphWidth * TextGlyphHeight;

	if (fail_reason) {
		*fail_reason = 0;
	}
	if (fail_colors) {
		*fail_colors = 0;
	}

	uint32_t colors[CellPixels]  = {};
	int counts[CellPixels]       = {};
	uint8_t color_of[CellPixels] = {};
	int used                     = 0;

	const auto* cell = source +
	                   static_cast<size_t>(y + ContentYOffset) * source_width + x;
	int position = 0;
	for (int row = 0; row < TextGlyphHeight; ++row) {
		const auto* line = cell + static_cast<size_t>(row) * source_width;
		for (int col = 0; col < TextGlyphWidth; ++col, ++position) {
			const auto color = line[col];
			int i = 0;
			for (; i < used; ++i) {
				if (colors[i] == color) {
					break;
				}
			}
			if (i == used) {
				// Ink, the dithered background and the highlight bar are the
				// most a text cell can hold; anything richer is not a glyph
				// cell.
				if (used == MaxTextCellColors) {
					if (fail_reason) {
						*fail_reason = 1;
						*fail_colors = used;
					}
					return false;
				}
				colors[used] = color;
				counts[used] = 0;
				++used;
			}
			++counts[i];
			color_of[position] = static_cast<uint8_t>(i);
		}
	}

	if (used < 2) {
		if (fail_reason) {
			*fail_reason = 2;
			*fail_colors = used;
		}
		return false;
	}

	int matches = 0;
	for (int candidate = 0; candidate < used; ++candidate) {
		if (counts[candidate] < MinGlyphInkPixels ||
		    counts[candidate] > MaxGlyphInkPixels) {
			continue;
		}
		GlyphMask mask = {};
		for (int i = 0; i < CellPixels; ++i) {
			if (color_of[i] == candidate) {
				mask[i >> 3] |= static_cast<uint8_t>(0x80u >> (i & 7));
			}
		}
		const auto known_record = lookup_glyph_mask(mask);
		if (known_record == 0) {
			continue;
		}
		if (++matches > 1) {
			if (fail_reason) {
				*fail_reason = 4;
				*fail_colors = used;
			}
			return false;
		}
		record = known_record;
		if (cell_mask) {
			*cell_mask = mask;
		}
		ink    = colors[candidate];
		int best = -1;
		for (int i = 0; i < used; ++i) {
			if (i != candidate && (best < 0 || counts[i] > counts[best])) {
				best = i;
			}
		}
		background = best >= 0 ? colors[best] : colors[candidate];
	}
	if (matches != 1) {
		if (fail_reason) {
			*fail_reason = 3;
			*fail_colors = used;
		}
		return false;
	}
	return true;
}

// 是/否选择框的像素同样盖在文字上面；框的状态定义在文件后半段。
bool sea2_yesno_box_covers(int x, int y);

// 这一像素是否被一扇"比 order 更晚画出来"的登记遮挡物盖住：签名仍然有效的
// cover_rect，或窗口管线登记、order 更晚的窗口。被盖住的像素弃权——既不能
// 证明这一格还在，也不能证明它没了。
bool sea2_pixel_under_newer_cover(const int x_fb, const int y_fb,
                                  const uint32_t order)
{
	// 是/否选择框每帧都重画在文字上面，框里的像素对文字识别一律弃权；
	// 框比文字格晚出现，无须比 order。
	if (sea2_yesno_box_covers(x_fb, y_fb)) {
		return true;
	}
	for (size_t i = 0; i < cover_rect_count; ++i) {
		const auto& rect = cover_rects[i];
		if (!rect.signature_valid || rect.order <= order) {
			continue;
		}
		if (x_fb >= rect.x && x_fb < rect.x + rect.width &&
		    y_fb >= rect.y && y_fb < rect.y + rect.height) {
			return true;
		}
	}
	return sea2_hd_window_covers(x_fb, y_fb, order);
}

// 对话框、窗口这类不透明面板会压住文字的一部分。面板的边框是雕刻花纹，本身
// 就含笔画色的像素，所以任何“按颜色统计”的判据都会被它污染。旧判据要求
// 整行干净，遮挡物恰好横压行中间列时（是/否选择框就是这种形态）一行都不
// 干净，整格掉回低清繁体。改为矩形弃权：比这一格更晚画出的登记遮挡矩形内
// 的像素弃权，其余可见像素必须与记下的字形逐像素吻合（字形内是笔画色、
// 字形外是底纸色，一个反例都不许有），才确认这一格是这个字。绘制端仍整格
// 画高清，被压的像素随后原样贴回，遮挡物永远压在最上层。
bool identify_text_cell_partly_covered(const uint32_t* source,
                                       const int source_width, const uint16_t x,
                                       const uint16_t y, const GlyphMask& mask,
                                       uint32_t& background, uint32_t& ink,
                                       uint16_t* out_rows = nullptr,
                                       int* fail_reason = nullptr,
                                       int* fail_colors = nullptr,
                                       const uint32_t order = 0,
                                       int* out_rect_abstain = nullptr)
{
	constexpr int CellPixels        = TextGlyphWidth * TextGlyphHeight;
	constexpr int MaxCellColors     = 8;
	constexpr int MaxForeignPercent = 80;
	constexpr int MinVisibleStrokes = 6;

	// 比这一格更晚画出的登记遮挡矩形内的像素：弃权。
	uint8_t rect_abstain[CellPixels] = {};
	int rect_abstained                = 0;
	for (int row = 0; row < TextGlyphHeight; ++row) {
		for (int col = 0; col < TextGlyphWidth; ++col) {
			const int i = row * TextGlyphWidth + col;
			if (sea2_pixel_under_newer_cover(static_cast<int>(x) + col,
			                                 static_cast<int>(y) + ContentYOffset + row,
			                                 order)) {
				rect_abstain[i] = 1;
				++rect_abstained;
			}
		}
	}
	if (out_rect_abstain) {
		*out_rect_abstain = rect_abstained;
	}

	if (fail_reason) {
		*fail_reason = 0;
	}
	if (fail_colors) {
		*fail_colors = 0;
	}
	const auto set_fail = [&](const int code) {
		if (fail_reason && *fail_reason == 0) {
			*fail_reason = code;
		}
	};

	const auto* cell =
	        source + static_cast<size_t>(y + ContentYOffset) * source_width + x;

	uint32_t colors[MaxCellColors] = {};
	int counts[MaxCellColors]      = {};
	uint8_t color_of[CellPixels]   = {};
	int used                       = 0;
	int position                   = 0;
	for (int row = 0; row < TextGlyphHeight; ++row) {
		const auto* line = cell + static_cast<size_t>(row) * source_width;
		for (int col = 0; col < TextGlyphWidth; ++col, ++position) {
			const auto color = line[col];
			int i            = 0;
			for (; i < used; ++i) {
				if (colors[i] == color) {
					break;
				}
			}
			if (i == used) {
				if (used == MaxCellColors) {
					set_fail(10);
					if (fail_colors) {
						*fail_colors = used;
					}
					return false;
				}
				colors[used++] = color;
			}
			++counts[i];
			color_of[position] = static_cast<uint8_t>(i);
		}
	}
	// 两种颜色且没有任何矩形弃权，说明根本没有东西压在上面，那是普通识别
	// 的活。有矩形弃权时遮挡物的纸色可能恰好与文字底纸色相同，这一格仍靠
	// 可见像素确认。
	if (used < 3 && rect_abstained == 0) {
		set_fail(11);
		if (fail_colors) {
			*fail_colors = used;
		}
		return false;
	}

	int mask_pixels = 0;
	for (int i = 0; i < CellPixels; ++i) {
		if (mask[i / 8] & (0x80u >> (i % 8))) {
			++mask_pixels;
		}
	}
	if (mask_pixels < MinGlyphInkPixels || mask_pixels > MaxGlyphInkPixels) {
		set_fail(12);
		if (fail_colors) {
			*fail_colors = used;
		}
		return false;
	}

	int best_score = -1;
	uint32_t best_ink = 0;
	uint32_t best_bg  = 0;
	for (int cand = 0; cand < used; ++cand) {
		if (counts[cand] < MinGlyphInkPixels || counts[cand] > MaxGlyphInkPixels) {
			continue;
		}
		// 底纸是除了笔画色之外出现最多的那个颜色。
		int bg_i = -1;
		for (int i = 0; i < used; ++i) {
			if (i != cand && (bg_i < 0 || counts[i] > counts[bg_i])) {
				bg_i = i;
			}
		}
		if (bg_i < 0) {
			continue;
		}
		const auto bg_color = colors[bg_i];
		int vis_ink  = 0;
		int mismatch = 0;
		int foreign  = 0;
		for (int i = 0; i < CellPixels; ++i) {
			if (rect_abstain[i]) {
				continue;
			}
			const auto color   = colors[color_of[i]];
			const bool in_mask = (mask[i >> 3] & (0x80u >> (i & 7))) != 0;
			if (color == colors[cand]) {
				if (in_mask) {
					++vis_ink;
				} else {
					++mismatch;
				}
			} else if (color == bg_color) {
				if (in_mask) {
					++mismatch;
				}
			} else {
				// 没登记成矩形的遮挡物（面板、指针）压在上面：同样弃权。
				++foreign;
			}
		}
		const int abstain = rect_abstained + foreign;
		// 一点都没被压住，说明这格本来就不是这套颜色，别抢普通识别的工作。
		if (abstain == 0) {
			set_fail(13);
			if (fail_colors) {
				*fail_colors = used;
			}
			continue;
		}
		// 可见像素里有一个反例（笔画位露底纸、空白位露笔画色）就说明这一格
		// 已经不是记下的这个字形了，弃权救不了它。
		if (mismatch != 0) {
			set_fail(17);
			if (fail_colors) {
				*fail_colors = used;
			}
			continue;
		}
		if (vis_ink < MinVisibleStrokes) {
			set_fail(15);
			if (fail_colors) {
				*fail_colors = used;
			}
			continue;
		}
		if (abstain * 100 > CellPixels * MaxForeignPercent) {
			set_fail(16);
			if (fail_colors) {
				*fail_colors = used;
			}
			continue;
		}
		const int score = vis_ink * 100 - abstain;
		if (score > best_score) {
			best_score = score;
			best_ink   = colors[cand];
			best_bg    = bg_color;
		}
	}
	if (best_score < 0) {
		return false;
	}
	ink        = best_ink;
	background = best_bg;
	if (out_rows) {
		// 被压住的格子照旧整格画高清，绘制端再逐像素贴回遮挡物，行掩码留空。
		*out_rows = 0;
	}
	return true;
}

// 不可用菜单项是把字形画成 50% 网点：只有一半笔画像素落在画面上，普通的
// 逐帧识别当然读不出来。但这一格是字库 blit 画上去的，记录号是已知的，所以
// 只要验证“两种棋盘相位里有一种和画面对得上”就可以确认它确实是这个字。
bool identify_text_cell_stipple(const uint32_t* source, const int source_width,
                                const uint16_t x, const uint16_t y,
                                const GlyphMask& mask, const bool have_pointer,
                                const int pointer_x, const int pointer_y,
                                uint32_t& ink, uint32_t& background,
                                int* out_phase = nullptr,
                                const int min_strokes = 4)
{
	constexpr int CellPixels = TextGlyphWidth * TextGlyphHeight;
	const auto* cell =
	        source + static_cast<size_t>(y + ContentYOffset) * source_width + x;

	// 指针盖住的像素不参与判定：它把底下的一半笔画换成了自己的颜色。
	// 指针像素不靠位置排除，而是按颜色判定：只要不是这一格的笔画色或底色，
	// 就来自指针（箭头、四向光标）。这样无论指针形状多大都不会误伤笔画。
	(void)have_pointer;
	(void)pointer_x;
	(void)pointer_y;

	uint32_t colors[8] = {};
	int counts[8]      = {};
	int used           = 0;
	for (int row = 0; row < TextGlyphHeight; ++row) {
		const auto* line = cell + static_cast<size_t>(row) * source_width;
		for (int col = 0; col < TextGlyphWidth; ++col) {
			const auto c = line[col];
			int i        = 0;
			for (; i < used; ++i) {
				if (colors[i] == c) {
					break;
				}
			}
			if (i == used) {
				if (used == 8) {
					return false;
				}
				colors[used++] = c;
			}
			++counts[i];
		}
	}
	if (used < 2) {
		return false;
	}
	int bg_i = 0;
	for (int i = 1; i < used; ++i) {
		if (counts[i] > counts[bg_i]) {
			bg_i = i;
		}
	}
	int ink_i = -1;
	for (int i = 0; i < used; ++i) {
		if (i != bg_i && (ink_i < 0 || counts[i] > counts[ink_i])) {
			ink_i = i;
		}
	}
	if (ink_i < 0) {
		return false;
	}
	background = colors[bg_i];

	// 笔画色不按出现次数挑：指针盖住大半格时它的颜色可能比笔画还多。
	// 逐个候选色 × 两种棋盘相位去试，取和字形最吻合的那个。
	int best_err = CellPixels + 1;
	int best_ink = -1;
	int best_phase = 0;
	for (int cand = 0; cand < used; ++cand) {
		if (cand == bg_i) {
			continue;
		}
		for (int phase = 0; phase < 2; ++phase) {
			int errors  = 0;
			int strokes = 0;
			for (int row = 0; row < TextGlyphHeight; ++row) {
				const auto* line = cell + static_cast<size_t>(row) * source_width;
				for (int col = 0; col < TextGlyphWidth; ++col) {
					const int i = row * TextGlyphWidth + col;
					const bool in_mask =
					        (mask[i >> 3] & (0x80u >> (i & 7))) != 0;
					const auto c = line[col];
					// 既不是笔画色也不是底色的像素只可能来自指针，跳过。
					if (c != colors[cand] && c != background) {
						continue;
					}
					if (!in_mask) {
						if (c != background) {
							++errors;
						}
						continue;
					}
					const bool parity = (((x + col) + (y + row)) & 1) == phase;
					if (parity) {
						++strokes;
						if (c != colors[cand]) {
							++errors;
						}
					} else if (c != background) {
						++errors;
					}
				}
			}
			if (strokes >= min_strokes && errors < best_err) {
				best_err   = errors;
				best_ink   = cand;
				best_phase = phase;
			}
		}
	}
	if (best_ink >= 0 && best_err * 25 <= CellPixels) {
		ink = colors[best_ink];
		if (out_phase) {
			*out_phase = best_phase;
		}
		return true;
	}
	return false;
}

// 网点字的显示色：笔画和纸色各占一半，画出来就是原界面那种淡灰字。
uint32_t stipple_display_gray(const uint32_t ink, const uint32_t background)
{
	uint32_t gray = 0;
	for (int shift = 0; shift <= 16; shift += 8) {
		const uint32_t a = (ink >> shift) & 0xff;
		const uint32_t b = (background >> shift) & 0xff;
		gray |= ((a + b) / 2) << shift;
	}
	return gray;
}

// The mouse pointer is drawn on top of the text, and it replaces the pixels it
// covers with its own colours. The pattern then no longer indexes a record and
// the cell would keep the game's traditional character. The cell knows which
// glyph the renderer blitted there, so the pixels are checked against that very
// shape instead: the ink is the colour that fills the glyph, the background the
// colour that fills the rest.
//
// The pointer is a thin outline sprite, so it only paints a few dozen extra
// ink coloured pixels over the paper and hides almost none of the glyph. Those
// pixels are allowed to sit on the background - they are copied back on top of
// the tile afterwards - while the glyph itself still has to be followed
// closely, which is what keeps a different character, a panel or another scene
// from being replaced.
bool identify_text_cell_while_covered(const uint32_t* source,
                                      const int source_width, const uint16_t x,
                                      const uint16_t y, const GlyphMask& mask,
                                      uint32_t& background, uint32_t& ink)
{
	constexpr int CellPixels = TextGlyphWidth * TextGlyphHeight;

	int mask_pixels = 0;
	for (int i = 0; i < CellPixels; ++i) {
		if (mask[i / 8] & (0x80u >> (i % 8))) {
			++mask_pixels;
		}
	}
	if (mask_pixels < MinGlyphInkPixels || mask_pixels > MaxGlyphInkPixels) {
		return false;
	}
	const int free_pixels = CellPixels - mask_pixels;

	uint32_t colors[CellPixels]  = {};
	int counts[CellPixels]       = {};
	uint8_t color_of[CellPixels] = {};
	int used                     = 0;

	const auto* cell = source +
	                   static_cast<size_t>(y + ContentYOffset) * source_width + x;
	int position = 0;
	for (int row = 0; row < TextGlyphHeight; ++row) {
		const auto* line = cell + static_cast<size_t>(row) * source_width;
		for (int col = 0; col < TextGlyphWidth; ++col, ++position) {
			const auto color = line[col];
			int i = 0;
			for (; i < used; ++i) {
				if (colors[i] == color) {
					break;
				}
			}
			if (i == used) {
				if (used >= MaxTextCellColors) {
					return false;
				}
				colors[used++] = color;
			}
			++counts[i];
			color_of[position] = static_cast<uint8_t>(i);
		}
	}

	int best            = -1;
	int best_score      = -1;
	for (int c = 0; c < used; ++c) {
		int on_glyph  = 0;
		int off_glyph = 0;
		for (int i = 0; i < CellPixels; ++i) {
			if (color_of[i] != c) {
				continue;
			}
			if (mask[i / 8] & (0x80u >> (i % 8))) {
				++on_glyph;
			} else {
				++off_glyph;
			}
		}
		// The ink has to fill the glyph closely. The pointer paints a small
		// outline over the paper, so spare pixels are tolerated much more
		// loosely than the glyph itself.
		//
		// 这两个比例是它唯一的安全边界：一处普通画面（地面网点、砖墙、图案）
		// 的两种颜色大致各占一半，落在字形上的和落在空白上的几乎一样多，所以
		// 只要要求“笔画基本填满字形、空白基本是纸色”，非文字的画面就被挡在
		// 外面。放得越松，旧画面留下的空格就越容易被当成字画到新画面上。
		if (on_glyph * 100 < mask_pixels * 75) {
			continue;
		}
		// 空白区域里的笔画像素只可能来自指针，所以这里必须收得很紧：更新一次
		// 画面后没有写字的地方往往整片都是图案，放宽就会把图案画成字。
		if (off_glyph * 100 > free_pixels * 35) {
			continue;
		}
		const int score = (on_glyph * 100) / mask_pixels -
		                  (off_glyph * 100) / free_pixels;
		if (score > best_score) {
			best_score = score;
			best       = c;
		}
	}
	if (best < 0) {
		return false;
	}
	ink = colors[best];

	int shade = -1;
	for (int i = 0; i < used; ++i) {
		if (i != best && (shade < 0 || counts[i] > counts[shade])) {
			shade = i;
		}
	}
	if (shade < 0) {
		return false;
	}
	background = colors[shade];
	return background != ink;
}

// The game writes its text in whole lines, so one line is painted with one ink
// and one paper. When the pointer hides a cell so much that its own pixels can
// no longer name the character, the glyph the renderer blitted there is still
// correct - the colours of the cell beside it say how to paint it.
//
// Borrowing is only safe when the cell really belongs to that line, so plenty
// of its pixels have to carry the borrowed paper or ink (the pointer adds at
// most a few dozen colours of its own).
//
// Colours alone are not enough: an empty cell of a black menu bar is made of
// exactly the paper and ink a cell beside it names, so a cell that no longer
// holds any text would be painted with the character of the previous screen and
// leave it behind as a ghost. The glyph the renderer blitted there is therefore
// checked as well: some of its strokes have to be visible through the pointer,
// and the paper has to show beside them, exactly as the stored shape expects.
constexpr int BorrowedColourRatio = 70;
// The pointer outline is thin and its inside is transparent, so a glyph it
// covers still shows its own strokes. Empty paper shows none, and the few
// pixels of the outline that happen to fall on the shape are far too few to
// pass this.
constexpr int BorrowedMinInkPixels   = 6;
constexpr int BorrowedMinInkRatio    = 20;
constexpr int BorrowedMinPaperRatio  = 50;

bool text_cell_matches_colors(const uint32_t* source, const int source_width,
                              const uint16_t x, const uint16_t y,
                              const GlyphMask& mask, const uint32_t background,
                              const uint32_t ink)
{
	constexpr int CellPixels = TextGlyphWidth * TextGlyphHeight;

	if (background == ink) {
		return false;
	}
	int mask_pixels = 0;
	for (int i = 0; i < CellPixels; ++i) {
		if (mask[i / 8] & (0x80u >> (i % 8))) {
			++mask_pixels;
		}
	}
	if (mask_pixels < MinGlyphInkPixels || mask_pixels > MaxGlyphInkPixels) {
		return false;
	}
	const int free_pixels = CellPixels - mask_pixels;

	int expected                      = 0;
	int ink_on_glyph                  = 0;
	int paper_off_glyph               = 0;
	uint32_t colors[MaxTextCellColors] = {};
	int used                           = 0;

	const auto* cell = source +
	                   static_cast<size_t>(y + ContentYOffset) * source_width + x;
	for (int row = 0; row < TextGlyphHeight; ++row) {
		const auto* line = cell + static_cast<size_t>(row) * source_width;
		for (int col = 0; col < TextGlyphWidth; ++col) {
			const auto color  = line[col];
			const bool on_glyph = mask[(row * TextGlyphWidth + col) / 8] &
			                      (0x80u >> ((row * TextGlyphWidth + col) % 8));
			if (color == ink && on_glyph) {
				++ink_on_glyph;
			} else if (color == background && !on_glyph) {
				++paper_off_glyph;
			}
			if (color == background || color == ink) {
				++expected;
				continue;
			}
			int i = 0;
			for (; i < used; ++i) {
				if (colors[i] == color) {
					break;
				}
			}
			if (i == used) {
				if (used == MaxTextCellColors) {
					return false;
				}
				colors[used++] = color;
			}
		}
	}
	if (ink_on_glyph < BorrowedMinInkPixels) {
		return false;
	}
	if (ink_on_glyph * 100 < mask_pixels * BorrowedMinInkRatio) {
		return false;
	}
	if (paper_off_glyph * 100 < free_pixels * BorrowedMinPaperRatio) {
		return false;
	}
	return expected * 100 >= CellPixels * BorrowedColourRatio;
}

// The game paints its own mouse pointer into the same framebuffer as the text,
// so a simplified tile would hide it. Every pixel that does not carry the
// expected glyph colour (ink on the glyph, background everywhere else) can only
// come from the pointer, because the cell held nothing but that glyph when it
// was registered. Those pixels are copied back unchanged, so the pointer stays
// on top of the simplified text instead of disappearing underneath it.
void restore_pointer_pixels(const uint32_t* source, const int source_width,
                            uint32_t* destination,
                            const int destination_stride, const uint16_t x,
                            const uint16_t y, const GlyphMask& mask,
                            const uint32_t background, const uint32_t ink,
                            const bool stipple = false,
                            const int stipple_phase = 0)
{
	const auto* cell = source +
	                   static_cast<size_t>(y + ContentYOffset) * source_width + x;
	for (int row = 0; row < TextGlyphHeight; ++row) {
		const auto* line = cell + static_cast<size_t>(row) * source_width;
		auto* dst_line   = destination +
		                 static_cast<size_t>((y + ContentYOffset) * HdScale +
		                                     row * HdScale) *
		                     destination_stride +
		                 static_cast<size_t>(x) * HdScale;
		for (int col = 0; col < TextGlyphWidth; ++col) {
			const int position = row * TextGlyphWidth + col;
			bool ink_here =
			        (mask[position / 8] & (0x80u >> (position % 8))) != 0;
			// 网点字只有落在该棋盘相位上的那一半笔画画在纸上，另一半是底纸色。
			// 必须按真实相位判定，否则每一笔都会被当成指针像素盖回低清字形。
			if (stipple) {
				const bool parity =
				        ((((x + col) + (y + row)) & 1) == stipple_phase);
				ink_here = ink_here && parity;
			}
			const auto color = line[col];
			if (color == (ink_here ? ink : background)) {
				continue;
			}
			for (int dy = 0; dy < HdScale; ++dy) {
				auto* dst = dst_line +
				            static_cast<size_t>(dy) * destination_stride +
				            col * HdScale;
				for (int dx = 0; dx < HdScale; ++dx) {
					dst[dx] = color;
				}
			}
		}
	}
}

// 登记遮挡矩形内的像素：高清瓦片已经在那儿画过字（或贴回的像素恰好是笔画
// 色/底纸色而逃过了逐像素还原），这里把源像素整块贴回，遮挡物压在最上层。
// 与 sea2_pixel_under_newer_cover 同一套判定：签名有效、order 更晚的
// cover_rect，或 order 更晚的窗口。
void restore_covered_pixels(const uint32_t* source, const int source_width,
                            uint32_t* destination,
                            const int destination_stride, const uint16_t x,
                            const uint16_t y, const uint32_t order)
{
	const auto* cell = source +
	                   static_cast<size_t>(y + ContentYOffset) * source_width + x;
	for (int row = 0; row < TextGlyphHeight; ++row) {
		const auto* line = cell + static_cast<size_t>(row) * source_width;
		auto* dst_line   = destination +
		                 static_cast<size_t>((y + ContentYOffset) * HdScale +
		                                     row * HdScale) *
		                     destination_stride +
		                 static_cast<size_t>(x) * HdScale;
		for (int col = 0; col < TextGlyphWidth; ++col) {
			const int x_fb = static_cast<int>(x) + col;
			const int y_fb =
			        static_cast<int>(y) + ContentYOffset + row;
			if (!sea2_pixel_under_newer_cover(x_fb, y_fb, order)) {
				continue;
			}
			const auto color = line[col];
			for (int dy = 0; dy < HdScale; ++dy) {
				auto* dst = dst_line +
				            static_cast<size_t>(dy) * destination_stride +
				            col * HdScale;
				for (int dx = 0; dx < HdScale; ++dx) {
					dst[dx] = color;
				}
			}
		}
	}
}

const sea2_glyph_map::Entry* glyph_map_entry(const uint16_t record)
{
	const auto index = record - sea2_glyph_map::FirstRecord;
	if (index >= sea2_glyph_map::RecordCount) {
		return nullptr;
	}
	return &sea2_glyph_map::kEntries[index];
}

uint16_t glyph_record_for(const uint32_t simplified)
{
	for (uint16_t i = 0; i < sea2_glyph_map::RecordCount; ++i) {
		if (sea2_glyph_map::kEntries[i].simplified == simplified) {
			return static_cast<uint16_t>(sea2_glyph_map::FirstRecord + i);
		}
	}
	for (const auto& extra : ExtraGlyphs) {
		if (extra.simplified == simplified) {
			return static_cast<uint16_t>(sea2_glyph_map::FirstRecord +
			                             extra.atlas_tile);
		}
	}
	return 0;
}

// A word of the original translation can stay the wrong word after every
// character of it was converted to its simplified form, because the conversion
// works one character at a time: the Taiwanese name "義大利" becomes "义大利",
// while the mainland name of the country is "意大利". Only the character that
// differs is replaced, and only when the rest of the word is on the very same
// line, so that no other occurrence of 义 can be changed by accident. The
// replaced character does not have to be the first one: in "待著" the second
// character has to become 着, so the word is matched in both directions.
struct TextWordPatch {
	uint32_t first;       // 词组第 1 个字符
	uint32_t second;      // 词组第 2 个字符；0 表示词组到此结束
	uint32_t third;       // 词组第 3 个字符；0 表示词组到此结束
	uint32_t replacement; // 把 position 处的字符换成它
	uint8_t position;     // 被替换的字符在词组中的下标（0..2）
};

constexpr std::array<TextWordPatch, 3> TextWordPatches = {{
	{0x4E49, 0x5927, 0x5229, 0x610F, 0}, // 义大利 -> 意大利
	{0x7528, 0x4E0D, 0x8457, 0x7740, 2}, // 用不著 -> 用不着
	{0x5F85, 0x8457, 0x0000, 0x7740, 1}, // 待著 -> 待着
}};

// The character that follows the given one on the same line, as far as the
// records of this screen are concerned. The word is patched from the records
// pass one filled in, so the replacement stays in place even while the pointer
// covers the neighbouring characters.
const TextCell* next_text_cell(const TextCell& cell, const uint16_t after_x,
                              const uint32_t simplified)
{
	const TextCell* found = nullptr;
	for (const auto& other : text_cells) {
		if (&other == &cell || !other.known || !other.verified) {
			continue;
		}
		if (std::abs(static_cast<int>(other.y) - static_cast<int>(cell.y)) > 1) {
			continue;
		}
		const int distance = static_cast<int>(other.x) - static_cast<int>(after_x);
		if (distance <= 0 || distance > TextGlyphWidth * 2) {
			continue;
		}
		const auto* entry = glyph_map_entry(other.record);
		if (!entry || entry->simplified != simplified) {
			continue;
		}
		if (!found || other.x < found->x) {
			found = &other;
		}
	}
	return found;
}

// The character that precedes the given one on the same line, the mirror image
// of next_text_cell. Needed when the replaced character is not the first one of
// the word, as in 待著 -> 待着.
const TextCell* prev_text_cell(const TextCell& cell, const uint16_t before_x,
                               const uint32_t simplified)
{
	const TextCell* found = nullptr;
	for (const auto& other : text_cells) {
		if (&other == &cell || !other.known || !other.verified) {
			continue;
		}
		if (std::abs(static_cast<int>(other.y) - static_cast<int>(cell.y)) > 1) {
			continue;
		}
		const int distance = static_cast<int>(before_x) - static_cast<int>(other.x);
		if (distance <= 0 || distance > TextGlyphWidth * 2) {
			continue;
		}
		const auto* entry = glyph_map_entry(other.record);
		if (!entry || entry->simplified != simplified) {
			continue;
		}
		if (!found || other.x > found->x) {
			found = &other;
		}
	}
	return found;
}

uint16_t patched_text_record(const TextCell& cell, const uint16_t record)
{
	const auto* entry = glyph_map_entry(record);
	if (!entry) {
		return record;
	}
	for (const auto& patch : TextWordPatches) {
		const uint32_t word[3] = {patch.first, patch.second, patch.third};
		if (patch.position > 2 || entry->simplified != word[patch.position]) {
			continue;
		}
		bool matched         = true;
		const TextCell* seen = &cell;
		for (int i = static_cast<int>(patch.position) - 1; i >= 0; --i) {
			seen = prev_text_cell(*seen, seen->x, word[i]);
			if (!seen) {
				matched = false;
				break;
			}
		}
		if (!matched) {
			continue;
		}
		seen = &cell;
		for (int i = patch.position + 1; i < 3 && word[i] != 0; ++i) {
			seen = next_text_cell(*seen, seen->x, word[i]);
			if (!seen) {
				matched = false;
				break;
			}
		}
		if (!matched) {
			continue;
		}
		const auto replacement = glyph_record_for(patch.replacement);
		if (replacement != 0) {
			return replacement;
		}
	}
	return record;
}

// 一行里每个像素都必须正好是这一行该有的颜色：字形内是笔画色，字形外是底纸色；
// 网点字还要求只有落在该棋盘相位上的那一半才是笔画。只有这样的行才允许被高清
// 瓦片覆盖，其余行一律保持游戏原本的像素——压在上面的对话框、按钮、指针因此
// 永远不会被字穿透。
uint16_t text_cell_clean_rows(const uint32_t* source, const int source_width,
                              const uint16_t x, const uint16_t y,
                              const GlyphMask& mask, const uint32_t background,
                              const uint32_t ink, const bool stipple = false,
                              const int stipple_phase = 0)
{
	const auto* cell =
	        source + static_cast<size_t>(y + ContentYOffset) * source_width + x;
	uint16_t rows = 0;
	for (int row = 0; row < TextGlyphHeight; ++row) {
		const auto* line = cell + static_cast<size_t>(row) * source_width;
		bool clean       = true;
		for (int col = 0; col < TextGlyphWidth; ++col) {
			const int i = row * TextGlyphWidth + col;
			bool ink_here = (mask[i >> 3] & (0x80u >> (i & 7))) != 0;
			if (stipple) {
				ink_here = ink_here &&
				           ((((x + col) + (y + row)) & 1) == stipple_phase);
			}
			if (line[col] != (ink_here ? ink : background)) {
				clean = false;
				break;
			}
		}
		if (clean) {
			rows |= static_cast<uint16_t>(1u << row);
		}
	}
	return rows;
}

bool draw_text_cell(const uint16_t record, const uint16_t x, const uint16_t y,
                    const uint32_t background, const uint32_t ink,
                    uint32_t* destination, const int destination_stride,
                    const uint16_t row_mask = 0xffff)
{
	if (background == ink) {
		return true;
	}
	const auto* atlas = get_glyph_atlas();
	if (!atlas) {
		return false;
	}
	const auto index = glyph_atlas_tile(record);
	if (index < 0 ||
	    static_cast<size_t>(index) >= atlas->available.size() ||
	    !atlas->available[index]) {
		static int draw_fail_logged = 0;
		const bool is_symbol = record < sea2_glyph_map::FirstRecord;
		if (is_symbol && draw_fail_logged < 200) {
			++draw_fail_logged;
		}
		return false;
	}

	const auto tile_x = static_cast<int>(index % GlyphAtlasColumns) * GlyphTileWidth;
	const auto tile_y = static_cast<int>(index / GlyphAtlasColumns) * GlyphTileHeight;

	const auto br = static_cast<uint8_t>((background >> 16) & 0xff);
	const auto bg = static_cast<uint8_t>((background >> 8) & 0xff);
	const auto bb = static_cast<uint8_t>(background & 0xff);
	const auto ir = static_cast<uint8_t>((ink >> 16) & 0xff);
	const auto ig = static_cast<uint8_t>((ink >> 8) & 0xff);
	const auto ib = static_cast<uint8_t>(ink & 0xff);

	for (int row = 0; row < GlyphTileHeight; ++row) {
		// 行掩码里的 1 位对应一个源像素行（4 个高清行）。被面板压住的行
		// 直接跳过，目标画面保持游戏原本的像素，面板就不会被字穿透。
		if ((row_mask & static_cast<uint16_t>(1u << (row / HdScale))) == 0) {
			continue;
		}
		const auto* alpha_row = atlas->alpha.data() +
		                        static_cast<size_t>(tile_y + row) * atlas->width +
		                        tile_x;
		auto* dst = destination +
		            (static_cast<size_t>(y + ContentYOffset) * HdScale + row) *
		                    destination_stride +
		            static_cast<size_t>(x) * HdScale;
		for (int col = 0; col < GlyphTileWidth; ++col) {
			const auto alpha = alpha_row[col];
			dst[col]        = Bgrx8888(blend_channel(ir, br, alpha),
			                           blend_channel(ig, bg, alpha),
			                           blend_channel(ib, bb, alpha));
		}
	}
	return true;
}

bool inside_pointer_box(const int x_fb, const int y_fb, const int pointer_x,
                        const int pointer_y);

// Re-reads an ASCII digit cell from the framebuffer. The glyph shape has to be
// on screen in one single ink colour, exactly as the BIOS 8x8 bitmap expanded
// it, which is enough to tell a live number from one a screen change left
// behind. The most frequent other colour becomes the paper for the HD tile.
bool identify_ascii_cell(const uint32_t* source, const int source_width,
                         const AsciiCell& cell, const int pointer_x,
                         const int pointer_y, const bool have_pointer,
                         uint32_t& background, uint32_t& ink,
                         bool& cell_has_foreign)
{
	uint8_t expected[AsciiGlyphBytes] = {};
	ascii_mask(static_cast<int>(cell.digit), expected);
	const auto* top = source +
	                  static_cast<size_t>(cell.y + ContentYOffset) *
	                          source_width +
	                  cell.x;

	// 这个像素是不是被"压在这一格上面"的东西盖住了：指针框，或者比这一格
	// 晚画、签名仍然有效的整块美术。被盖住的像素不参与判断——看不见的东西
	// 既不能算命中，也不能算反证；只有露在外面的像素才说明这一格还在不在。
	const auto occluded = [&](const int x_fb, const int y_fb) {
		if (have_pointer &&
		    inside_pointer_box(x_fb, y_fb, pointer_x, pointer_y)) {
			return true;
		}
		for (size_t i = 0; i < cover_rect_count; ++i) {
			const auto& rect = cover_rects[i];
			if (!rect.signature_valid || rect.order <= cell.order) {
				continue;
			}
			if (x_fb >= rect.x && x_fb < rect.x + rect.width &&
			    y_fb >= rect.y && y_fb < rect.y + rect.height) {
				return true;
			}
		}
		// 游戏用大块 rep stosb 画出来的对话框/窗口不在 cover_rects 里，单独
		// 按 order 判断一层：比这一格晚画、且仍然有效的窗口同样算作遮挡。
		// 这样数字被对话框压住一半时，只有露出来的部分参与识别，和文字格
		// 的处理一致，不会因为"露出的笔画显示纸色"而整格掉回低清。
		//
		// 数字和同一扇窗口里的文字一样，是窗口的内容，不是被窗口盖住的东西：
		// 承载它的面板被重画、刷新了 order，也不能反过来遮住自己里面的数字。
		// 只有跨在格子上、比这一格画得更晚的窗口才算遮挡（ascii_window_occluded）。
		if (ascii_window_occluded(x_fb, y_fb,
		                          static_cast<int>(cell.x),
		                          static_cast<int>(cell.y), cell.order)) {
			return true;
		}
		return false;
	};

	// 这一格的颜色不是固定的：整屏淡入、昼夜切换、面板重画都会把笔画色和纸色
	// 一起换掉，被对话框压住时一格里更会出现三种以上的颜色。所以这里不比"等于
	// 某个具体颜色"，只看露出来的像素是否自洽：
	//   1. 笔画位置上基本是同一种颜色，且这种颜色几乎不落在空白位置上；
	//   2. 空白位置上基本是另一种颜色，和笔画色确实不同；
	//   3. 露出来的笔画位置上几乎没有纸色——有就说明这一格已经不是这个字形了。
	// 淡入时两种颜色一起变暗，这三条照样成立，于是画面还在暗处就能换成高清，
	// 不必等淡入结束。
	int known_glyph = 0;
	int known_blank = 0;
	uint32_t glyph_colours[AsciiGlyphBytes * AsciiGlyphHeight] = {};
	int glyph_counts[AsciiGlyphBytes * AsciiGlyphHeight]      = {};
	int glyph_used                                            = 0;
	uint32_t blank_colours[AsciiGlyphBytes * AsciiGlyphHeight] = {};
	int blank_counts[AsciiGlyphBytes * AsciiGlyphHeight]       = {};
	int blank_used                                             = 0;
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const uint8_t bits = expected[row];
		const auto* line   = top + static_cast<size_t>(row) * source_width;
		const int y_fb     = static_cast<int>(cell.y) + ContentYOffset + row;
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			// 被指针或后画的窗口压住的像素弃权：它既不能证明这一格还在，
			// 也不能证明它没了。
			if (occluded(static_cast<int>(cell.x) + col, y_fb)) {
				continue;
			}
			const bool on_glyph = (bits & (0x80u >> col)) != 0;
			const auto colour   = line[col];
			auto* colours       = on_glyph ? glyph_colours : blank_colours;
			auto* counts        = on_glyph ? glyph_counts : blank_counts;
			int& used           = on_glyph ? glyph_used : blank_used;
			++(on_glyph ? known_glyph : known_blank);
			int i = 0;
			for (; i < used; ++i) {
				if (colour_close(colours[i], colour)) {
					break;
				}
			}
			if (i == used) {
				colours[used] = colour;
				counts[used]  = 0;
				++used;
			}
			++counts[i];
		}
	}
	if (known_glyph == 0 || known_blank == 0) {
		return false;
	}

	// 认不出来就是认不出来。这里曾经有一条"整格正好是面板纸色就当作数字已
	// 识别"的捷径（意为底色已铺、数字还没落笔）：对话框的纸色和面板纸色是
	// 同一个颜色，对话框盖住整格时画面与那个中间态一模一样，这条捷径会把
	// 高清数字画到对话框上面。中间态本来也没有可画的笔画，等游戏的 blit 或
	// 扫描重新登记即可，不需要靠猜。

	// 笔画色逐个候选去试：对话框压住大半笔画时，被压住那一块的颜色可能比笔画
	// 本身还多。所以不按出现次数直接决定，而要求它主要落在字形上。
	int best_score   = -1;
	int best_matched = 0;
	uint32_t best_ink = 0;
	for (int cand = 0; cand < glyph_used; ++cand) {
		int off = 0;
		for (int i = 0; i < blank_used; ++i) {
			if (colour_close(blank_colours[i], glyph_colours[cand])) {
				off += blank_counts[i];
			}
		}
		const int matched = glyph_counts[cand];
		if (matched < MinGlyphInkPixels) {
			continue;
		}
		// 笔画色必须明显更密集地落在字形上，而不是"完全不落在空白上"。
		// 面板底色本身可能是花纹：两色抖动的底里也会出现与笔画同色的像素，
		// 它们按背景的比例铺满空白，但仍比字形上的密度低一半左右，不能据此
		// 判成"字形不在了"。真正换掉的画面，笔画色会均匀散在空白上，密度比
		// 接近 1，这一条就会把它挡住。
		if (matched * 100 * known_blank <= off * known_glyph * 150) {
			continue;
		}
		if (matched - off > best_score) {
			best_score   = matched - off;
			best_matched = matched;
			best_ink     = glyph_colours[cand];
		}
	}
	if (best_score < 0) {
		return false;
	}
	ink = best_ink;

	// 纸色是空白位置上最常见的、且与笔画色确实不同的颜色。对话框压住大半空白
	// 时众数会变成对话框的颜色，这时若记忆里的纸色还露着一小块，就用记忆值。
	int paper_best = -1;
	for (int i = 0; i < blank_used; ++i) {
		if (colour_close(blank_colours[i], ink)) {
			continue;
		}
		if (paper_best < 0 || blank_counts[i] > blank_counts[paper_best]) {
			paper_best = i;
		}
	}
	if (paper_best < 0) {
		return false;
	}
	background = blank_colours[paper_best];
	if (cell.colors_valid) {
		for (int i = 0; i < blank_used; ++i) {
			if (colour_close(blank_colours[i], cell.background) &&
			    blank_counts[i] * 4 >= known_blank) {
				background = cell.background;
				break;
			}
		}
	}

	// 露出来的笔画位置却显示纸色，就是字形已经不在的直接证据。
	int glyph_paper = 0;
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const uint8_t bits = expected[row];
		const auto* line   = top + static_cast<size_t>(row) * source_width;
		const int y_fb     = static_cast<int>(cell.y) + ContentYOffset + row;
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			if ((bits & (0x80u >> col)) == 0) {
				continue;
			}
			if (occluded(static_cast<int>(cell.x) + col, y_fb)) {
				continue;
			}
			if (colour_close(line[col], background)) {
				++glyph_paper;
			}
		}
	}
	const int visible_on = best_matched + glyph_paper;
	if (best_matched * 100 < known_glyph * 20) {
		return false;
	}
	if (glyph_paper * 100 > visible_on * 15) {
		return false;
	}

	// 露在外面、既不是笔画色也不是纸色的像素，就是压在上面的东西（对话框、
	// 按钮、指针）。它们不影响识别，绘制后原样贴回。
	cell_has_foreign = false;
	for (int row = 0; row < AsciiGlyphHeight && !cell_has_foreign; ++row) {
		const auto* line = top + static_cast<size_t>(row) * source_width;
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			const auto colour = line[col];
			if (!colour_close(colour, ink) && !colour_close(colour, background)) {
				cell_has_foreign = true;
				break;
			}
		}
	}
	return true;
}

// 数字被对话框、按钮这类不透明面板压住一部分时，和文字是同一个问题：面板的
// 边框和纸色本身就可能含笔画色的像素，任何"按颜色统计"的判据都会被污染。
// 文字走的是逐行干净行判定，这里对数字用同一套办法：只要还有几整行和字形
// 逐像素完全吻合（字形内=笔画色、字形外=纸色），就确认这一格还是这个数字。
// 被盖住的像素在绘制时由 ascii_cell_cover_mask 原样贴回，于是露出的笔画继续
// 保持高清，面板仍然压在最上层。这条路径不依赖窗口/整块美术是否已登记。
bool identify_ascii_cell_partly_covered(const uint32_t* source,
                                        const int source_width,
                                        const AsciiCell& cell,
                                        uint32_t& background, uint32_t& ink)
{
	constexpr int CellPixels        = AsciiGlyphWidth * AsciiGlyphHeight;
	constexpr int MaxCellColors     = 8;
	constexpr int MinCleanRows      = 3;
	constexpr int MinVisibleStrokes = 4;
	constexpr int MaxForeignPercent = 80;

	uint8_t mask[AsciiGlyphBytes] = {};
	ascii_mask(static_cast<int>(cell.digit), mask);

	const auto* top = source +
	                  static_cast<size_t>(cell.y + ContentYOffset) *
	                          source_width +
	                  cell.x;

	uint32_t colors[MaxCellColors] = {};
	int counts[MaxCellColors]      = {};
	uint8_t color_of[CellPixels]   = {};
	int used                       = 0;
	int position                   = 0;
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const auto* line = top + static_cast<size_t>(row) * source_width;
		for (int col = 0; col < AsciiGlyphWidth; ++col, ++position) {
			const auto color = line[col];
			int i            = 0;
			for (; i < used; ++i) {
				if (colors[i] == color) {
					break;
				}
			}
			if (i == used) {
				if (used == MaxCellColors) {
					return false;
				}
				colors[used++] = color;
			}
			++counts[i];
			color_of[position] = static_cast<uint8_t>(i);
		}
	}
	// 只有两种颜色说明没有东西压在上面，那是普通识别的活。
	if (used < 3) {
		return false;
	}

	int best_score    = -1;
	uint32_t best_ink = 0;
	uint32_t best_bg  = 0;
	for (int cand = 0; cand < used; ++cand) {
		if (counts[cand] < MinGlyphInkPixels) {
			continue;
		}
		int bg_i = -1;
		for (int i = 0; i < used; ++i) {
			if (i != cand && (bg_i < 0 || counts[i] > counts[bg_i])) {
				bg_i = i;
			}
		}
		if (bg_i < 0) {
			continue;
		}
		const auto bg_color = colors[bg_i];
		int clean_rows      = 0;
		int ink_on_mask     = 0;
		int foreign         = 0;
		for (int row = 0; row < AsciiGlyphHeight; ++row) {
			bool row_clean = true;
			for (int col = 0; col < AsciiGlyphWidth; ++col) {
				const int i      = row * AsciiGlyphWidth + col;
				const auto color = colors[color_of[i]];
				const bool in_mask =
				        (mask[i / 8] & (0x80u >> (i % 8))) != 0;
				if (color == colors[cand]) {
					if (in_mask) {
						++ink_on_mask;
					} else {
						row_clean = false;
					}
				} else if (color == bg_color) {
					if (in_mask) {
						row_clean = false;
					}
				} else {
					++foreign;
					row_clean = false;
				}
			}
			if (row_clean) {
				++clean_rows;
			}
		}
		if (foreign == 0) {
			continue;
		}
		if (clean_rows < MinCleanRows) {
			continue;
		}
		if (ink_on_mask < MinVisibleStrokes) {
			continue;
		}
		if (foreign * 100 > CellPixels * MaxForeignPercent) {
			continue;
		}
		const int score = clean_rows * 100 + ink_on_mask;
		if (score > best_score) {
			best_score = score;
			best_ink   = colors[cand];
			best_bg    = bg_color;
		}
	}
	if (best_score < 0) {
		return false;
	}
	ink        = best_ink;
	background = best_bg;
	return true;
}

bool draw_ascii_digit(const AsciiCell& cell, const uint32_t background,
                      const uint32_t ink, uint32_t* destination,
                      const int destination_stride,
                      const uint8_t* keep = nullptr)
{
	const auto* atlas = get_glyph_atlas();
	if (!atlas) {
		return false;
	}
	const int index =
	        AsciiFirstAtlasTile + static_cast<int>(cell.digit) - AsciiTileFor;
	if (index >= static_cast<int>(atlas->available.size()) ||
	    !atlas->available[index]) {
		return false;
	}

	const int tile_x =
	        (index % GlyphAtlasColumns) * GlyphTileWidth;
	const int tile_y =
	        (index / GlyphAtlasColumns) * GlyphTileHeight;
	const int x0 = static_cast<int>(cell.x) * HdScale;
	const int y0 =
	        (static_cast<int>(cell.y) + ContentYOffset) * HdScale;

	const auto br = static_cast<uint8_t>((background >> 16) & 0xff);
	const auto bg = static_cast<uint8_t>((background >> 8) & 0xff);
	const auto bb = static_cast<uint8_t>(background & 0xff);
	const auto ir = static_cast<uint8_t>((ink >> 16) & 0xff);
	const auto ig = static_cast<uint8_t>((ink >> 8) & 0xff);
	const auto ib = static_cast<uint8_t>(ink & 0xff);

	// Take the low resolution glyph away first: every source pixel it covers
	// becomes paper, so no blocky remnant survives beside the smooth tile.
	uint8_t mask[AsciiGlyphBytes] = {};
	ascii_mask(static_cast<int>(cell.digit), mask);
	for (int row = 0; row < DigitAtlasTileHeight / HdScale; ++row) {
		const uint8_t bits = mask[row];
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			if (!(bits & (0x80u >> col))) {
				continue;
			}
			// 被后画的整块美术压住的像素不属于这一格，不能擦成纸色。
			if (keep && (keep[row] & (0x80u >> col))) {
				continue;
			}
			for (int dy = 0; dy < HdScale; ++dy) {
				auto* dst = destination +
				            static_cast<size_t>(y0 + row * HdScale + dy) *
				                    destination_stride +
				            x0 + col * HdScale;
				for (int dx = 0; dx < HdScale; ++dx) {
					dst[dx] = Bgrx8888(br, bg, bb);
				}
			}
		}
	}

	// The tile is alpha only, so blending it here keeps the paper that the
	// game painted and merely replaces the strokes.
	for (int row = 0; row < DigitAtlasTileHeight; ++row) {
		const auto* alpha_row = atlas->alpha.data() +
		                        static_cast<size_t>(tile_y + row) *
		                                atlas->width +
		                        tile_x;
		auto* dst = destination +
		            static_cast<size_t>(y0 + row) * destination_stride + x0;
		for (int col = 0; col < DigitAtlasTileWidth; ++col) {
			// 4x 瓦片的一列对应源图的一列：压住的那一块整列都不画。
			if (keep && (keep[row / HdScale] & (0x80u >> (col / HdScale)))) {
				continue;
			}
			const auto alpha = alpha_row[col];
			if (alpha == 0) {
				continue;
			}
			const auto existing = dst[col];
			dst[col]            = Bgrx8888(
                    blend_channel(ir, (existing >> 16) & 0xff, alpha),
                    blend_channel(ig, (existing >> 8) & 0xff, alpha),
                    blend_channel(ib, existing & 0xff, alpha));
		}
	}
	return true;
}

// 被后画的整块美术压住的像素：把游戏这一帧的像素原样贴回。合成缓冲会沿用上
// 一帧，不贴回就会把上一帧的高清笔画留在对话框上面。
void restore_ascii_covered_pixels(const uint32_t* source, const int source_width,
                                  uint32_t* destination,
                                  const int destination_stride,
                                  const AsciiCell& cell,
                                  const uint8_t* keep)
{
	const auto* top = source +
	                  static_cast<size_t>(cell.y + ContentYOffset) * source_width +
	                  cell.x;
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const uint8_t bits = keep[row];
		if (bits == 0) {
			continue;
		}
		const auto* line = top + static_cast<size_t>(row) * source_width;
		auto* dst_line = destination +
		                 static_cast<size_t>((cell.y + ContentYOffset) * HdScale +
		                                     row * HdScale) *
		                         destination_stride +
		                 static_cast<size_t>(cell.x) * HdScale;
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			if (!(bits & (0x80u >> col))) {
				continue;
			}
			const auto color = line[col];
			for (int dy = 0; dy < HdScale; ++dy) {
				auto* dst = dst_line +
				            static_cast<size_t>(dy) * destination_stride +
				            col * HdScale;
				for (int dx = 0; dx < HdScale; ++dx) {
					dst[dx] = color;
				}
			}
		}
	}
}

// The game paints its own arrow straight into the frame buffer, and its flat
// body covers whatever lies under it. Those pixels carry the pointer colours,
// not the line's, so every test that reads a cell has to step around them.
bool inside_pointer_box(const int x_fb, const int y_fb, const int pointer_x,
                        const int pointer_y)
{
	const int box_left = pointer_x - PointerBoxSlack;
	const int box_top  = pointer_y - PointerBoxSlack;
	return x_fb >= box_left && x_fb < box_left + PointerBoxWidth &&
	       y_fb >= box_top && y_fb < box_top + PointerBoxHeight;
}

// 这一格里"还看得见的自己"：没有被 keep 标成异色像素的像素，按字形分成墨色位
// 和纸色位两堆数出来。对话框的纸色和面板纸色是同一个颜色，只看颜色永远分不出
// "盖住"和"自己"；但被盖住时笔画位一定不再是墨色，墨色可见数掉到 0 就说明数字
// 已经被压住了，这时候再画高清数字就是穿透。
//
// 指针框内的像素照样参与统计，不再整块剔除。指针是镂空的细线箭头，36x40 的框
// 远比它的本体大，框里大部分像素其实还是底下的画面；而指针的描边、箭尾用的就是
// 面板墨色和纸色，颜色上认不出"这是指针写的"。能确定的只有反过来的事：颜色仍然
// 是这一格自己的像素，一定没被指针碰过，必须继续算"露出来的自己"。否则指针只是
// 从格子旁边擦过，整格证据就被框一起吃掉了，数字会平白退回低清。
constexpr int AsciiMinOpenInk   = 2;
constexpr int AsciiMinOpenPaper = 2;

void ascii_cell_open_counts(const AsciiCell& cell, const uint8_t* keep,
                            int& open_ink, int& open_paper, int& open_total)
{
	open_ink   = 0;
	open_paper = 0;
	open_total = 0;
	uint8_t glyph[AsciiGlyphBytes] = {};
	ascii_mask(static_cast<int>(cell.digit), glyph);
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const uint8_t bits = glyph[row];
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			if (keep[row] & (0x80u >> col)) {
				continue;
			}
			++open_total;
			if (bits & (0x80u >> col)) {
				++open_ink;
			} else {
				++open_paper;
			}
		}
	}
}

// Only a cell the arrow really sits on may fall back to remembered colours. A
// generous "near the pointer" test is not good enough: on a scene whose paper
// happens to be the same palette colour as the old line's paper, every cell of
// the old block counts as covered, and the whole block then stays on screen
// repainted with colours that are merely close to the new artwork - a grid of
// faint ghosts around the pointer.
bool ascii_cell_under_pointer(const AsciiCell& cell, const int pointer_x,
                              const int pointer_y)
{
	const int box_left  = pointer_x - PointerBoxSlack;
	const int box_top   = pointer_y - PointerBoxSlack;
	const int cell_left = static_cast<int>(cell.x);
	const int cell_top  = static_cast<int>(cell.y) + ContentYOffset;
	return box_left < cell_left + AsciiGlyphWidth &&
	       box_left + PointerBoxWidth > cell_left &&
	       box_top < cell_top + AsciiGlyphHeight &&
	       box_top + PointerBoxHeight > cell_top;
}

// The HD tile covers the whole 8x16 cell including the paper, so a pointer that
// sits on the digit would be painted over. Every pixel that carries neither the
// ink nor the paper can only come from the pointer, and those are copied back
// unchanged - the same rule the Han text uses. Only the pointer's own body may
// be stamped back: any other foreign colour is a stale ink or paper, and it
// must not bring the blocky glyph of the game back over the smooth tile.
void restore_ascii_pointer_pixels(const uint32_t* source, const int source_width,
                                  uint32_t* destination,
                                  const int destination_stride,
                                  const AsciiCell& cell, const int pointer_x,
                                  const int pointer_y, const uint32_t background,
                                  const uint32_t ink, const bool anywhere = false,
                                  int* stamped = nullptr)
{
	uint8_t mask[AsciiGlyphBytes] = {};
	ascii_mask(static_cast<int>(cell.digit), mask);
	const auto* top = source +
	                  static_cast<size_t>(cell.y + ContentYOffset) * source_width +
	                  cell.x;
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const uint8_t bits = mask[row];
		const auto* line   = top + static_cast<size_t>(row) * source_width;
		auto* dst_line = destination +
		                 static_cast<size_t>((cell.y + ContentYOffset) * HdScale +
		                                     row * HdScale) *
		                         destination_stride +
		                 static_cast<size_t>(cell.x) * HdScale;
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			const bool on_glyph = (bits & (0x80u >> col)) != 0;
			const auto color    = line[col];
			if (color == (on_glyph ? ink : background)) {
				continue;
			}
			if (stamped) {
				++(*stamped);
			}
			if (!anywhere &&
			    !inside_pointer_box(static_cast<int>(cell.x) + col,
			                        static_cast<int>(cell.y) + ContentYOffset +
			                                row,
			                        pointer_x, pointer_y)) {
				continue;
			}
			for (int dy = 0; dy < HdScale; ++dy) {
				auto* dst = dst_line +
				            static_cast<size_t>(dy) * destination_stride +
				            col * HdScale;
				for (int dx = 0; dx < HdScale; ++dx) {
					dst[dx] = color;
				}
			}
		}
	}
}

// The game draws its own arrow, and its tail is a solid sprite that can cover a
// part of the 8x16 cell and paint over the strokes. The colours of the cell can
// therefore not be read by looking at single pixels any more. What still holds
// is the shape: one colour has to fill the strokes that remain visible while the
// paper shows beside them. The same test rejects a cell that a scene change has
// turned into something else, which is what keeps the old date from lingering
// when the pointer happens to rest on it.
constexpr int MaxAsciiCellColors = 24;

// The vote may only be trusted when what is left really is a glyph: a stroke
// pixel carries the ink and every other pixel the paper. A cell that straddles
// two flat areas of the screen - the edge of a highlighted line, the rim of a
// panel - leaves strokes that are the paper of one area and paper that is the
// colour of the other, and the vote then names the paper as the ink. Such a tile
// is drawn in the colour of the paper it lies on and only its faint antialiased
// rim stays visible: a ghost numeral right next to the pointer. Anything outside
// the two voted colours (including a pointer pixel escaping its box) means the
// shape no longer names them.
constexpr int CoveredVoteForeignRatio = 10;

bool identify_ascii_cell_while_covered(const uint32_t* source,
                                       const int source_width,
                                       const AsciiCell& cell,
                                       const int pointer_x, const int pointer_y,
                                       uint32_t& background, uint32_t& ink)
{
	constexpr int CellPixels = AsciiGlyphWidth * AsciiGlyphHeight;

	// The arrow is rooted at its hotspot and its flat body covers whatever is
	// under it. Those pixels must not take part in the vote: on a dark panel
	// the pointer's own colour can outvote the real strokes, and the tile would
	// then come out in that colour and stay on screen as a smear. Only what is
	// visible around the sprite is counted.
	constexpr int MinVisibleStrokes = 8;

	uint8_t mask[AsciiGlyphBytes] = {};
	ascii_mask(static_cast<int>(cell.digit), mask);

	int mask_pixels = 0;
	for (int i = 0; i < CellPixels; ++i) {
		if (mask[i / 8] & (0x80u >> (i % 8))) {
			++mask_pixels;
		}
	}
	if (mask_pixels < MinGlyphInkPixels || mask_pixels > CellPixels - 8) {
		return false;
	}

	uint32_t colors[MaxAsciiCellColors] = {};
	int counts[MaxAsciiCellColors]      = {};
	uint8_t color_of[CellPixels]        = {};
	int used                            = 0;

	const auto* top = source +
	                  static_cast<size_t>(cell.y + ContentYOffset) * source_width +
	                  cell.x;
	int position     = 0;
	int visible_mask = 0;
	int visible_free = 0;
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const int y_fb   = static_cast<int>(cell.y) + ContentYOffset + row;
		const auto* line = top + static_cast<size_t>(row) * source_width;
		for (int col = 0; col < AsciiGlyphWidth; ++col, ++position) {
			// Anything inside the pointer's own box is left out of the vote.
			color_of[position] = 0xff;
			if (inside_pointer_box(static_cast<int>(cell.x) + col, y_fb,
			                       pointer_x, pointer_y)) {
				continue;
			}
			const auto color = line[col];
			int i            = 0;
			for (; i < used; ++i) {
				if (colors[i] == color) {
					break;
				}
			}
			if (i == used) {
				if (used >= MaxAsciiCellColors) {
					return false;
				}
				colors[used++] = color;
			}
			++counts[i];
			color_of[position] = static_cast<uint8_t>(i);
			if (mask[position / 8] & (0x80u >> (position % 8))) {
				++visible_mask;
			} else {
				++visible_free;
			}
		}
	}
	// Too little of the cell is out in the open to name its colours; the
	// remembered colours are used instead, if they still fit what is visible.
	if (visible_mask < MinVisibleStrokes || visible_free < MinVisibleStrokes) {
		return false;
	}

	int best       = -1;
	int best_score = -1;
	for (int c = 0; c < used; ++c) {
		int on_glyph  = 0;
		int off_glyph = 0;
		for (int i = 0; i < CellPixels; ++i) {
			if (color_of[i] != c) {
				continue;
			}
			if (mask[i / 8] & (0x80u >> (i % 8))) {
				++on_glyph;
			} else {
				++off_glyph;
			}
		}
		// The ink has to fill the strokes closely. The pointer covers a part of
		// them, so a missing part is tolerated, while the paper is allowed to
		// carry a few pointer pixels.
		if (on_glyph * 100 < visible_mask * 55) {
			continue;
		}
		if (off_glyph * 100 > visible_free * 60) {
			continue;
		}
		const int score = (on_glyph * 100) / visible_mask -
		                  (off_glyph * 100) / visible_free;
		if (score > best_score) {
			best_score = score;
			best       = c;
		}
	}
	if (best < 0) {
		return false;
	}
	ink = colors[best];

	int shade = -1;
	for (int i = 0; i < used; ++i) {
		if (i != best && (shade < 0 || counts[i] > counts[shade])) {
			shade = i;
		}
	}
	if (shade < 0) {
		return false;
	}
	background = colors[shade];
	if (background == ink) {
		return false;
	}
	int foreign = 0;
	for (int i = 0; i < CellPixels; ++i) {
		if (color_of[i] == 0xff) {
			continue;
		}
		const bool on_glyph = (mask[i / 8] & (0x80u >> (i % 8))) != 0;
		if (colors[color_of[i]] != (on_glyph ? ink : background)) {
			++foreign;
		}
	}
	if (foreign * 100 >
	    (visible_mask + visible_free) * CoveredVoteForeignRatio) {
		return false;
	}
	return true;
}

// The pointer can cover so much of a cell that the shape left on screen can no
// longer name the colours of the line. What is left still has to agree with the
// colours the cell was last read with, and only the pixels outside the pointer's
// own body are judged: the sprite paints over the strokes, so counting its
// pixels would reject a cell that is perfectly intact underneath. When next to
// nothing is left, the remembered colours are trusted; a cell a screen change
// turned into something else keeps very few of them and is not painted.
//
// The agreement has to be practically complete. Everything outside the sprite is
// either the ink or the paper, so a real cell agrees in every one of those pixels;
// a stale cell on another scene only agrees where that scene happens to share its
// paper colour, and the sand of a port map is the very cream the dialog paper
// uses - a loose test there repaints the whole old number block as ghosts.
constexpr int CoveredMinVisiblePixels = 6;
constexpr int CoveredMinAgreeRatio    = 90;

bool ascii_cell_visible_matches(const uint32_t* source, const int source_width,
                                const AsciiCell& cell, const int pointer_x,
                                const int pointer_y, uint32_t& background,
                                uint32_t& ink)
{
	if (background == ink) {
		return false;
	}
	uint8_t mask[AsciiGlyphBytes] = {};
	ascii_mask(static_cast<int>(cell.digit), mask);

	int visible = 0;
	int direct  = 0;
	int swapped = 0;

	const auto* top = source +
	                  static_cast<size_t>(cell.y + ContentYOffset) * source_width +
	                  cell.x;
	for (int row = 0; row < AsciiGlyphHeight; ++row) {
		const uint8_t bits = mask[row];
		const int y_fb     = static_cast<int>(cell.y) + ContentYOffset + row;
		const auto* line   = top + static_cast<size_t>(row) * source_width;
		for (int col = 0; col < AsciiGlyphWidth; ++col) {
			if (inside_pointer_box(static_cast<int>(cell.x) + col, y_fb,
			                       pointer_x, pointer_y)) {
				continue;
			}
			const bool on_glyph = (bits & (0x80u >> col)) != 0;
			const auto color    = line[col];
			// 既不是墨色也不是纸色，只能来自压在上面的东西（对话框、按钮）。
			// 这一帧它不表态，否则对话框压住一半就会把整格判成对不上。
			if (color != ink && color != background) {
				continue;
			}
			++visible;
			if (color == (on_glyph ? ink : background)) {
				++direct;
			}
			if (color == (on_glyph ? background : ink)) {
				++swapped;
			}
		}
	}
	// Almost the whole cell is hidden by the sprite, so nothing on screen can
	// contradict the colours it was last read with and they are kept. Not
	// painting would leave the game's own blocky glyph visible right where the
	// pointer is pointing, which is worse than any stale colour.
	if (visible < CoveredMinVisiblePixels) {
		return true;
	}
	if (direct * 100 >= visible * CoveredMinAgreeRatio) {
		return true;
	}
	// A highlighted line swaps paper and ink. The remembered pair still names
	// the colours of the cell, only the other way round.
	if (swapped * 100 >= visible * CoveredMinAgreeRatio) {
		std::swap(background, ink);
		return true;
	}
	return false;
}

bool has_simplified_glyph(const uint16_t record)
{
	const auto* atlas = get_glyph_atlas();
	if (!atlas) {
		return false;
	}
	const auto index = glyph_atlas_tile(record);
	return index >= 0 && static_cast<size_t>(index) < atlas->available.size() &&
	       atlas->available[index];
}

} // namespace

uint16_t sea2_hd_trace_loadseg = 0;
bool sea2_hd_string_trace = false;
uint32_t sea2_hd_glyph_watch = 0;

// ---------------------------------------------------------------------------
// 游戏内窗口识别
// ---------------------------------------------------------------------------
// 对话框、面板底色是游戏直接 rep stosb 写进 planar 显存的：既不经过
// 0x0636/0x0653 的 blitter，也不经过 paging.h 的 inline 写入口（见诊断交接
// 文档 §5）。VGA_UnchainedEGA_Handler::writeHandler() 是这类写入唯一的漏斗，
// 所以记账放在那里：每个字节记下"哪些平面被写过"，合成时再把位图聚成矩形。
//
// 只有同时满足下面三点的矩形才登记为窗口：
//   1. 由连续字节写出来（不是零星像素），尺寸不低于 64x48；
//   2. 内部是一块纯色纸面；
//   3. 四周有一圈与纸色不同的边框（面板花纹不会形成这样的整块纯色加边框）。
//
// 窗口登记后每帧只核对边框上的 32 个采样点，不采内容区（内容会滚动）。被
// 更新的窗口或指针盖住的采样点直接跳过，因此"部分被遮挡"不会让记录作废；
// 只有露出来的边框也持续不符，才判定窗口真的消失。
constexpr int WindowWriteColumns = 80;   // planar 每行字节数（640/8）
constexpr int WindowWriteRows    = 480;
constexpr int WindowWriteBytes   = WindowWriteColumns * WindowWriteRows;

// 窗口识别阈值按场景分组。不同场景的界面尺寸、纸面分割方式、存活判据差异
// 很大（例如建筑内菜单只有 75x97，港口整屏则要防装饰纹理误登记）。所有阈值
// 集中放进 Profile，各识别函数只读取当前场景对应的一套，避免调一个场景的
// 阈值时把其它场景的判据一起改掉。新增场景特殊规则时在 window_profile_active
// 里分流并新增一套配置，不要在识别流程里散落 scene_in_building 条件。
struct WindowProfile {
	int min_width;
	int min_height;
	int min_area;
	int paper_min_percent;
	int ring_min_percent;
	int ring_strong_percent;
	int ring_side_min_percent;
	int ring_only_paper_min_percent;
	int solid_paper_ring_min_percent;
	int small_panel_paper_min_percent;
	int border_mismatch_percent;
	int small_panel_border_mismatch_percent;
	int min_exposed_samples;
	int lost_frames;
	int candidate_age;
	uint32_t candidate_stable_frames;
	uint32_t accum_still_batches;
	int candidate_retry_limit;
	// 样式扫描（纸面块检测）
	int style_min_span;
	int style_min_paper_percent;
	int style_ink_gap;
	int style_max_ink_gap;
	bool style_break_on_frame_gap;
	int style_min_block_width;
	int style_min_block_height;
	int style_narrow_block_max_width;
	int style_narrow_block_border_margin;
	int style_min_overlap_percent;
	// 形状化窗口检测与边框环核验
	int flat_min_fill_percent;
	int border_ring_band;
	int border_ring_side_min_percent;
	// 与底图参考逐像素相同的占比达到此值则视为底图面板重绘（0=关闭）
	int base_same_reject_percent;
	// 面积门槛豁免（建筑内小菜单）
	bool allow_small_area;
	int small_area_paper_min_percent;
	int small_area_ring_min_percent;
	int small_area_side_min_percent;
	// 建筑内从左侧开始的大片横向重绘不算窗口
	int reject_left_wide_x_max;
	int reject_left_wide_min_width;
	// 形状匹配
	int shape_iou_min_percent;
	int shape_iou_wide_extra;
};

const WindowProfile& window_profile_default()
{
	// 通用场景：港口、航海、新游戏、赌博等。沿用原有严格门槛。
	static const WindowProfile profile = {
	        .min_width                         = 64,
	        .min_height                        = 48,
	        // 够大的才算窗口。头像框、标签、局部重绘这类小块一旦登记就会
	        // mask 住一片底图，面板关闭后要好几百毫秒才撤销，看起来就是残留
	        // 了一块低清。
	        .min_area                          = 160 * 80,
	        .paper_min_percent                 = 45,
	        .ring_min_percent                  = 50,
	        .ring_strong_percent               = 50,
	        .ring_side_min_percent             = 25,
	        .ring_only_paper_min_percent       = 30,
	        .solid_paper_ring_min_percent      = 20,
	        .small_panel_paper_min_percent     = 55,
	        .border_mismatch_percent           = 75,
	        .small_panel_border_mismatch_percent = 40,
	        .min_exposed_samples               = 8,
	        .lost_frames                       = 3,
	        .candidate_age                     = 4,
	        .candidate_stable_frames           = 2,
	        .accum_still_batches               = 4,
	        .candidate_retry_limit             = 3,
	        .style_min_span                    = 96,
	        .style_min_paper_percent           = 45,
	        .style_ink_gap                     = 28,
	        .style_max_ink_gap                 = 28,
	        .style_break_on_frame_gap          = false,
	        .style_min_block_width             = 96,
	        .style_min_block_height            = 40,
	        .style_narrow_block_max_width      = 0,
	        .style_narrow_block_border_margin  = 0,
	        .style_min_overlap_percent         = 70,
	        .flat_min_fill_percent             = 55,
	        .border_ring_band                  = 0,
	        .border_ring_side_min_percent      = 0,
	        .base_same_reject_percent          = 0,
	        .allow_small_area                  = false,
	        .small_area_paper_min_percent      = 0,
	        .small_area_ring_min_percent       = 0,
	        .small_area_side_min_percent       = 0,
	        .reject_left_wide_x_max            = 0,
	        .reject_left_wide_min_width        = 0,
	        .shape_iou_min_percent             = 85,
	        .shape_iou_wide_extra              = 7,
	};
	return profile;
}

const WindowProfile& window_profile_building()
{
	// 建筑内：界面较小（码头主菜单实测约 75x97），菜单/面板都是整块一次性
	// 画完的，候选年龄与稳定帧压到最低；样式扫描放宽窄纸面与文字间隙，但要
	// 用更硬的纸色 + 四边边框证据防止小块纸色纹理误登记。
	static const WindowProfile profile = {
	        .min_width                         = 64,
	        .min_height                        = 48,
	        .min_area                          = 64 * 48,
	        .paper_min_percent                 = 45,
	        .ring_min_percent                  = 50,
	        .ring_strong_percent               = 50,
	        .ring_side_min_percent             = 25,
	        .ring_only_paper_min_percent       = 30,
	        .solid_paper_ring_min_percent      = 20,
	        .small_panel_paper_min_percent     = 55,
	        .border_mismatch_percent           = 75,
	        .small_panel_border_mismatch_percent = 40,
	        .min_exposed_samples               = 8,
	        .lost_frames                       = 3,
	        .candidate_age                     = 1,
	        .candidate_stable_frames           = 1,
	        .accum_still_batches               = 1,
	        .candidate_retry_limit             = 3,
	        .style_min_span                    = 48,
	        .style_min_paper_percent           = 30,
	        .style_ink_gap                     = 28,
	        .style_max_ink_gap                 = 44,
	        .style_break_on_frame_gap          = true,
	        .style_min_block_width             = 48,
	        .style_min_block_height            = 40,
	        .style_narrow_block_max_width      = 96,
	        .style_narrow_block_border_margin  = 9,
	        .style_min_overlap_percent         = 70,
	        .flat_min_fill_percent             = 65,
	        .border_ring_band                  = 6,
	        .border_ring_side_min_percent      = 75,
	        .base_same_reject_percent          = 75,
	        .allow_small_area                  = true,
	        .small_area_paper_min_percent      = 50,
	        .small_area_ring_min_percent       = 50,
	        .small_area_side_min_percent       = 25,
	        .reject_left_wide_x_max            = 96,
	        .reject_left_wide_min_width        = 384,
	        .shape_iou_min_percent             = 85,
	        .shape_iou_wide_extra              = 7,
	};
	return profile;
}

const WindowProfile& window_profile_active()
{
	// 目前识别流程只分“建筑内”和“通用”两套上下文。后续若某个场景（航海、
	// 新游戏、赌博等）需要独立阈值，在这里按 sea2_scene / 场景状态分流即可。
	return scene_in_building ? window_profile_building()
	                         : window_profile_default();
}
// 事件提问框（实测约 192x48）与是/否确认框（约 144x56）都远小于
// WindowMinAreaPx，旧尺寸门会让它们重试几次后静默丢弃，从未登记成窗口，
// 压在它们下面的文字格因此弃权不到、整格掉回原版低清。豁免只认白名单里
// 实测过的精确尺寸，逐一全等匹配；发现新的真小窗口就往表里加一行。
// 不用宽高范围：范围判据会把资料框动画区里的伪窗口也放进来（实测 344,240
// 144x48：登记当帧 mism=0、次帧起边框签名 mism=20/32 永不归零——真窗口
// 打开期间恒为 0，它却贴着丢弃线下沿长期永生）。
// 是/否框曾有过 144x54 的捕获变体（写追踪按 8 像素格子切矩形、动画期分批
// 写入，候选比真框右移 2px 且丢顶部两行）；现在登记前由 YESNO 检测器的
// 精确矩形校正（见 window_finalize_candidate 里的 YESNOSNAP），表里不再需要。
// 另有旧实测"真提问框宽 136..192"：本轮日志只见过 192x48；若更窄的提问框
// 出现，会因不在表里而登记不了（表现为框内文字掉回低清），届时照实测加表。
constexpr std::pair<int, int> WindowSmallPanelSizes[] = {
	{192, 48},  // 事件提问框
	{144, 56},  // 是/否确认框
};
// 小面板有时没有可见边框（纯色纸面的提问框），ring 证据永远过不了线；
// 纸色占绝对多数时直接放行。
// 小面板纸色占比与失配门槛见 WindowProfile。
// 小面板（事件提问框 / 是/否确认框）的内容是静态的，开着时边框签名恒等于
// 登记值（实测失配恒为 0），因此存活核验可以比普通窗口严得多。底图上的
// 米黄很容易和纸色相近，只靠"纸色还在"证明不了窗口还在：关框后记录若永生，
// window_restore_pixels 会每帧把该矩形写回 4 倍原像素（残留低清矩形）。
// 小面板被压住（能核对的边框采样点太少）时允许保留的上限帧数。超过说明
// 它早就关掉了，只是"露出太少"这条规则在给它续命。
constexpr int WindowSmallPanelHiddenFrames = 180;

bool window_small_panel_size(const int width, const int height)
{
	return std::any_of(std::begin(WindowSmallPanelSizes),
	                   std::end(WindowSmallPanelSizes),
	                   [width, height](const std::pair<int, int>& size) {
		                   return width == size.first && height == size.second;
	                   });
}
constexpr int WindowFillRunBytes = 6;    // 一行至少 48 像素才算填充行
// 边框行（圆角、内嵌双线、投影）的填充宽度往往比中间的纯填充行窄或宽几个
// 像素。若要求每行字节范围完全相同，这些行会被丢掉，窗口就缺一条上边或
// 下边。允许宽度相近、大部分重叠的相邻行接续成同一块。
constexpr int WindowSpanWidthSlackBytes = 2;   // 相邻行宽度差不超过 16 像素
constexpr int WindowSpanOverlapPercent  = 50;

constexpr int WindowBorderSamples         = 32;
constexpr int WindowBorderInset           = 2;
// 宽高比超过这个值的一律不是游戏窗口：正常窗口最宽的是资料框 242x144，
// 宽扁长条是地平线、装饰纹、卷轴带的形状。
constexpr int WindowMaxAspectRatio        = 5;
// 一直在变（动画）的候选超过这个年龄就丢掉，不登记，免得占着候选表。
constexpr int WindowCandidateMaxAge       = 16;
// 遮挡判定按这么高的行带做：面板展开 / 收起时只停真正被盖住的那几带。
constexpr int WindowBandHeight            = 16;
constexpr int WindowMaxScreenPercent      = 60;
// 判定"被窗口盖住"时向外放宽几像素，把窗口自己那一圈边框也算进去。
constexpr int WindowOcclusionMargin       = 3;
// 一个写入矩形内部有多少比例的像素与参考框体对不上，才算它真的压在框体上。
// 面板换数值、刷新时几乎全对得上（只剩几个数字格），菜单 / 对话框会带来
// 大量新像素。这个判断只在矩形上做一次，不逐格决定画不画。
constexpr int WindowRectOccludePercent    = 12;

constexpr size_t MaxWindows          = 16;
constexpr size_t MaxWindowCandidates = 8;

// ---- 块级掩码判据（合并 / 形状匹配共用） ----
// 合并：两个候选真实覆盖的格子 IoU 低于这个值，且尺寸悬殊，就不是同一扇窗。
constexpr int WindowMergeIouMinPercent     = 20;
// 形状匹配：块内这么多比例的采样点关系位与底图一致，这块算"还是底图"。
constexpr int WindowShapeBlockMatchPercent = 80;

// ---- 块级帧差与样式块表共用的 8×8 分块 ----
// 写追踪只挂在 VGA planar 写入这一个漏斗上，链式写入 / DMA / 模式切换的
// 绘制它收不到。帧差与写追踪互为补充；样式扫描也复用同一套分块，把
// "纸面"从固定米黄 RGB 抽象成"块内足够均匀的任意颜色"。
constexpr int FrameDiffBlock = 8;
constexpr int FrameDiffCols  = VgaWidth / FrameDiffBlock;   // 80
constexpr int FrameDiffRows  = VgaHeight / FrameDiffBlock;  // 60
constexpr int FrameDiffLen   = FrameDiffCols * FrameDiffRows;
// 8x8 = 64 像素里超过四分之一变化，才算这个块变了。
constexpr int FrameDiffBlockPixelDelta = 16;
// 整屏变化（换场景 / 淡入淡出 / 大幅动画）超过这个比例就不当窗口来源。
// 窗口出现是"局部重绘"，动画场景的变化范围通常大得多；阈值收得太宽会
// 让新游戏这类持续动画画面每隔几帧冒出一批假候选，表现为画面反复闪烁。
constexpr int FrameDiffMaxPercent      = 12;
// 单个帧差候选的矩形也不能太大：覆盖小半个屏幕的"变化区"是动画，不是窗口。
constexpr int FrameDiffMaxRectPercent  = 20;

std::array<uint32_t, VgaWidth * VgaHeight> window_prev_frame = {};
bool window_prev_frame_valid = false;

// 样式扫描用的块主色表（每帧由 detect_dialogs_by_style 重新计算）。
struct StyleBlockInfo {
	uint32_t color = 0;
	uint8_t ratio  = 0;   // 主色在块内的占比（0..100）
};
std::array<StyleBlockInfo, FrameDiffLen> style_blocks = {};

bool sea2_hd_vga_write_trace = false;

std::array<uint8_t, WindowWriteBytes> vga_write_planes = {};
bool vga_write_dirty = false;
// 诊断构建（定案后回收）：写入状态的帧级快照。vga_write_dirty 在
// window_update 里就会被并进累积图后清掉，绘制/恢复阶段到达时恒为
// false；诊断门控靠这个快照识别"转场重画帧"（FRAME 事件 dirty=1 的帧）。
bool frame_writes_seen = false;
// 一扇窗口常常分很多批画完：人物属性面板一次只刷 8 行高的横带，单批永远
// 凑不出窗口要求的 48 行，于是整块界面从来没被登记过。这里把最近几批写入
// 叠在同一张图上，整块界面就能一次成形。连续若干批没有新字节、或累积到上限
// 时才切矩形并清空，避免把先后两个界面的写入粘成一块。
std::array<uint8_t, WindowWriteBytes> vga_write_accum = {};
uint32_t vga_write_accum_batches = 0;
uint32_t vga_write_accum_still   = 0;
constexpr uint32_t WindowAccumMaxBatches   = 16;
// 指针拖尾排除环：每次把写入批并进累积图时记下当刻的指针位置。箭头不是窗口
// 内容，可它每移动一次就在旧位置恢复背景、在新位置画箭头，这些写入和窗口写入
// 一样落进 vga_write_accum，最多滞留 WindowAccumMaxBatches 批。建筑内的
// force_low 写入循环用这个环的指针框并集做排除，右侧高清面板才不会跟着鼠标
// 扫过的路径掉回低清。环与累积图同生命周期：flush / 换场景 / 模式重置时同清。
struct PointerTrailPos {
	uint16_t x = 0;
	uint16_t y = 0;
};
std::array<PointerTrailPos, WindowAccumMaxBatches> pointer_trail_ring = {};
uint32_t pointer_trail_head  = 0;
uint32_t pointer_trail_count = 0;
// 这一批写入发生时的 blit_order。窗口登记时用它当 order，才能和数字格自己
// 记录的 order 比较先后：窗口 order 更大 = 窗口画在数字之上。
uint32_t vga_write_order = 0;
// 每一批写入（两次合成之间的连续写入）的编号，每批必增。blit_order 只在
// 真的发生 blit 时才增长，相邻两批之间没有 blit 时 order 完全相同，无法
// 区分先后；批次号才能准确回答"这块窗口是在整屏框体之后画的吗"。
uint32_t vga_write_batch = 0;
// 只按绘制次序比较、不掺批次号。数字/字形记录里没有批次号，用这个值表示
// "不比批次"，保持它们原有的判定行为。
constexpr uint32_t IgnoreWriteBatch = 0xffffffffu;

struct WindowRect {
	int x                = 0;
	int y                = 0;
	int width            = 0;
	int height           = 0;
	uint32_t order       = 0;
	// 创建这扇窗口的那一批写入的批次号。order 在相邻两批之间可能相同，
	// 批次号不会，所以"谁后画"以它为准。
	uint32_t batch       = 0;
	uint32_t paper       = 0;
	bool signature_valid = false;
	std::array<uint32_t, WindowBorderSamples> signature = {};
	// 登记签名时该采样点是否被指针压住。指针是游戏画进帧缓冲的，被压住的
	// 采样点取到的是箭头颜色；如果把它当签名存下来，指针一移开就会每帧
	// 判成"边框不符"，窗口被 WINDROP 后高清面板立刻穿透对话框。
	std::array<uint8_t, WindowBorderSamples> signature_known = {};
	uint8_t lost_frames   = 0;
	// 形状核验（四边雕刻纹）失败、且尚未被后续核验通过清除：菜单正在收起。
	// 置位期间窗口被排除出 force_low（不再无条件写回低清像素），与"保高清"
	// 掩码配合消除颜色核验宽限期的低清闪烁。形状核验只在建筑内运行
	//（profile 的 border_ring_side_min_percent > 0），此标志也不会在建筑外
	// 置位。
	bool shape_failed = false;
	uint16_t hidden_frames = 0;
	// 上一帧"这块写入到底是不是压在框体上的窗口"的判定结果（1=遮挡）。
	// 只在源帧与窗口集合都没变时复用，省掉下一帧重新逐点扫描整块矩形。
	uint8_t occlude_last = 0;
};

std::array<WindowRect, MaxWindows> window_rects = {};
size_t window_rect_count = 0;
uint32_t window_order = 0;

// ---- 建筑内菜单"保高清"掩码 ----
// 建筑内菜单 drop 之后，游戏帧缓冲在该矩形留下暗色残像素，脏矩形优化不再
// 重画亮底图；第2层按"src≠ref→写回"忠实复刻残影，露出区就是暗的低清残像。
// 掩码生效期间，第2层对掩码矩形内非 forced 像素跳过写回，保留第1层高清
// 底图。掩码只在 scene_in_building 为真时登记，寿命 Sea2MenuKeepMaskFrames
// 帧，黑屏换场景时整体丢弃。
constexpr unsigned long long Sea2MenuKeepMaskFrames = 30;
constexpr size_t MaxKeepMasks = 32;
struct KeepMaskRect {
	int x0 = 0;
	int y0 = 0;
	int x1 = 0;
	int y1 = 0;
	unsigned long long expire_frame = 0;
};
std::array<KeepMaskRect, MaxKeepMasks> keep_masks = {};
size_t keep_mask_count = 0;

// 登记一块"保高清"掩码：矩形向外扩 WindowOcclusionMargin（菜单雕刻边框
// 及外圈一两个像素也可能带残影），裁剪到屏内，Sea2MenuKeepMaskFrames 帧
// 后到期。已有未到期掩码完整覆盖本矩形时只刷新其到期时间（同一菜单的
// 提前登记与 drop 兜底登记、小块菜单完全落在大块菜单矩形内，都不重复
// 占位）。列表满时先回收已到期掩码，仍满则放弃新掩码（宁可漏不可溢出）。
void keep_mask_push(int x0, int y0, int x1, int y1)
{
	x0 = std::max(0, x0 - WindowOcclusionMargin);
	y0 = std::max(0, y0 - WindowOcclusionMargin);
	x1 = std::min(VgaWidth, x1 + WindowOcclusionMargin);
	y1 = std::min(VgaHeight, y1 + WindowOcclusionMargin);
	for (size_t i = 0; i < keep_mask_count; ++i) {
		auto& old = keep_masks[i];
		if (sea2_hd_frame_index >= old.expire_frame) {
			continue;
		}
		if (old.x0 <= x0 && old.y0 <= y0 && old.x1 >= x1 &&
		    old.y1 >= y1) {
			old.expire_frame =
			    sea2_hd_frame_index + Sea2MenuKeepMaskFrames;
			return;
		}
	}
	if (keep_mask_count >= MaxKeepMasks) {
		size_t compacted = 0;
		for (size_t i = 0; i < keep_mask_count; ++i) {
			if (sea2_hd_frame_index < keep_masks[i].expire_frame) {
				keep_masks[compacted++] = keep_masks[i];
			}
		}
		keep_mask_count = compacted;
	}
	if (keep_mask_count >= MaxKeepMasks) {
		return;
	}
	auto& mask = keep_masks[keep_mask_count++];
	mask.x0           = x0;
	mask.y0           = y0;
	mask.x1           = x1;
	mask.y1           = y1;
	mask.expire_frame = sea2_hd_frame_index + Sea2MenuKeepMaskFrames;
}

// 像素是否落在未到期掩码矩形内。列表为空时立即返回，第2层逐像素调用的
// 开销可以忽略。
bool keep_mask_active_at(int x, int y)
{
	for (size_t i = 0; i < keep_mask_count; ++i) {
		const auto& mask = keep_masks[i];
		if (sea2_hd_frame_index >= mask.expire_frame) {
			continue;
		}
		if (x >= mask.x0 && x < mask.x1 && y >= mask.y0 && y < mask.y1) {
			return true;
		}
	}
	return false;
}

// 整屏框体（港口 / 航海 / 建筑）最近一次被重绘时所在的写入批次。更早批次
// 的窗口已经被这次重绘盖掉，不再当作遮挡；同一批里的窗口是框体之后画的，
// 必须保留。这里用批次号而不是 blit_order：两批写入之间没有 blit 时 order
// 相同，靠 order 的等号去推断"同一批"会误杀后画的菜单（实测 mask=0%）。
uint32_t frame_base_batch = 0;
// 只有真的见过一次整屏框体重绘，frame_base_batch 才有意义。建筑内往往一次
// 都没有（子场景复用港口框体），这时不能拿 0 去过滤次序为 0 的早期窗口。
bool frame_base_known = false;
// 本帧逐个窗口矩形判定"它真的压在框体上"的结果（1=遮挡，0=其实只是框体
// 自己重画的一块）。window_restore_pixels 据此决定要不要恢复成 4 倍原始像素。
std::array<uint8_t, MaxWindows> window_occludes = {};
bool window_occludes_valid = false;
// 本帧在资料框矩形里识别到的成片纸面（每帧由 draw_frame_picture 重算）。
// 资料框开合是带状擦除动画，立绘不一定每帧都被重画；只要纸面还在屏上，
// 框体就仍然盖着下面的头像装饰外框，不能按底图铺高清。
bool profile_dialog_paper_on_screen = false;

// ---- 窗口候选的块级掩码 ----
// 候选不只是一个 AABB：帧差 / 写追踪真正覆盖的是若干 8x8 格子，L 形、
// 分叉的候选在包围盒里留下大片空洞。合并与形状匹配都在掩码上算 IoU，
// 避免"包围盒相交"被当成"真的重叠"。75 个 word，候选表 8 个。
constexpr int WindowMaskWords = (FrameDiffLen + 63) / 64;
struct WindowBlockMask {
	std::array<uint64_t, WindowMaskWords> words = {};

	bool test(const int index) const
	{
		return (words[index >> 6] >> (index & 63)) & 1ull;
	}
	void set(const int index)
	{
		words[index >> 6] |= 1ull << (index & 63);
	}
	void merge(const WindowBlockMask& other)
	{
		for (int i = 0; i < WindowMaskWords; ++i) {
			words[i] |= other.words[i];
		}
	}
	int count() const
	{
		int total = 0;
		for (int i = 0; i < WindowMaskWords; ++i) {
			auto word = words[i];
			while (word != 0) {
				word &= word - 1;
				++total;
			}
		}
		return total;
	}
};

// 矩形 -> 掩码：写追踪 / 样式扫描只知道矩形，按格子填满即可。
inline void window_mask_fill_rect(WindowBlockMask& mask, const int x0,
                                  const int y0, const int x1, const int y1)
{
	const int bx0 = std::clamp(x0 / FrameDiffBlock, 0, FrameDiffCols - 1);
	const int bx1 = std::clamp(x1 / FrameDiffBlock, 0, FrameDiffCols - 1);
	const int by0 = std::clamp(y0 / FrameDiffBlock, 0, FrameDiffRows - 1);
	const int by1 = std::clamp(y1 / FrameDiffBlock, 0, FrameDiffRows - 1);
	for (int by = by0; by <= by1; ++by) {
		for (int bx = bx0; bx <= bx1; ++bx) {
			mask.set(by * FrameDiffCols + bx);
		}
	}
}

// 掩码落在矩形内的实块数：确认包围盒交集里两边都有实块。
inline int window_mask_count_in_rect(const WindowBlockMask& mask, const int x0,
                                     const int y0, const int x1, const int y1)
{
	const int bx0 = std::clamp(x0 / FrameDiffBlock, 0, FrameDiffCols - 1);
	const int bx1 = std::clamp(x1 / FrameDiffBlock, 0, FrameDiffCols - 1);
	const int by0 = std::clamp(y0 / FrameDiffBlock, 0, FrameDiffRows - 1);
	const int by1 = std::clamp(y1 / FrameDiffBlock, 0, FrameDiffRows - 1);
	int total     = 0;
	for (int by = by0; by <= by1; ++by) {
		for (int bx = bx0; bx <= bx1; ++bx) {
			if (mask.test(by * FrameDiffCols + bx)) {
				++total;
			}
		}
	}
	return total;
}

// 两个掩码的交集 / 并集格数。
inline void window_mask_overlap(const WindowBlockMask& a,
                                const WindowBlockMask& b, int& inter, int& uni)
{
	inter = 0;
	uni   = 0;
	for (int i = 0; i < WindowMaskWords; ++i) {
		auto both   = a.words[i] & b.words[i];
		auto either = a.words[i] | b.words[i];
		while (both != 0) {
			both &= both - 1;
			++inter;
		}
		while (either != 0) {
			either &= either - 1;
			++uni;
		}
	}
}

struct WindowCandidate {
	int x0 = 0;
	int y0 = 0;
	int x1 = 0;
	int y1 = 0;
	uint32_t order = 0;
	uint32_t batch = 0;
	int age = 0;
	// 候选尺寸已经多少帧没有扩大。对话框展开 / 收起时矩形每帧都在变，这时
	// 登记会把动画的中间态当成窗口，底图跟着整块掉回低清。
	uint32_t stable_frames = 0;
	// 本帧合并时矩形变大过：本帧的稳定计数要归零。
	uint8_t resized = 0;
	bool used = false;
	// 同 WindowRect::occlude_last：上一帧的遮挡判定缓存。
	uint8_t occlude_last = 0;
	// 验收失败后已经重试过的帧数；超过 WindowCandidateRetryLimit 才丢弃。
	uint8_t reject_count = 0;
	// 候选真正覆盖的 8x8 格子。矩形来源的候选按格子填满；帧差来源的
	// 保留真实的 L 形 / 分叉形状。
	WindowBlockMask mask = {};
};

// window_finalize_candidate 的验收结果。
enum class WindowAccept {
	Registered,  // 已登记为窗口
	Retry,       // 画面层面暂时不达标（纸色 / 边框还没到位），可换下一帧再试
	Reject,      // 结构性拒绝，重试也不会通过
};

std::array<WindowCandidate, MaxWindowCandidates> window_candidates = {};

// 内景小画在 mode 12h 显存里的字节范围：(104,56)-(239,167)。
// x 字节 13..29，planar 偏移 = y*80 + x_byte，即 4493..13389。
constexpr uint32_t SceneVgaOffsetMin = 56 * 80 + 13;
constexpr uint32_t SceneVgaOffsetMax = 167 * 80 + 29;

struct SceneVgaSite {
	uint32_t count      = 0;
	uint32_t min_offset = 0xffffffffu;
	uint32_t max_offset = 0;
	uint8_t planes      = 0;
};

std::unordered_map<uint32_t, SceneVgaSite> scene_vga_sites = {};
uint32_t scene_vga_total    = 0;
uint32_t scene_vga_flush_at = 2048;

// 按写入点 (cs:ip) 聚合后整体重写，避免每字节一行日志。
#pragma endregion

// ============================================================================
// 模块 4 · 场景帧、VGA 写追踪与栈转储
// 写点聚合、blit 序列记录、场景帧重置/刷新、栈与 VGA 站点转储。
// ============================================================================
#pragma region Module 4 - Scene frames and VGA write tracing
void dump_scene_vga_sites()
{
	std::FILE* file = sea2_trace_fopen("sea2_scene_vga.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file, "cs:ip count min_off max_off planes\n");
	std::vector<std::pair<uint32_t, SceneVgaSite>> rows(scene_vga_sites.begin(),
	                                                    scene_vga_sites.end());
	std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
		return a.second.count > b.second.count;
	});
	for (const auto& row : rows) {
		std::fprintf(file, "%04X:%04X %u %u %u %02X\n",
		             static_cast<unsigned>(row.first >> 16),
		             static_cast<unsigned>(row.first & 0xffffu),
		             row.second.count, row.second.min_offset,
		             row.second.max_offset,
		             static_cast<unsigned>(row.second.planes));
	}
	std::fclose(file);
}

// 内景小画探针（仅 sea2_hd = trace 时生效）。内景画固定落在 (104,56)
// 136x112，这是运行时已经验证过的位置。
constexpr uint16_t SceneProbeX        = 104;
constexpr uint16_t SceneProbeY        = 56;
constexpr uint16_t SceneProbeWidth    = 136;
constexpr uint16_t SceneProbeHeight   = 112;
constexpr uint32_t SceneProbeMaxLines = 4000;

// 内景小画在显存里正好是 17 字节宽、112 行。逐帧统计这块矩形被写满了
// 多少，只有整块都写过的那一帧才是内景画真正成型的帧，参与写入的代码点
// 就是绘制例程所在的位置。
constexpr uint32_t SceneRectColumns   = SceneProbeWidth / 8;   // 17 字节
constexpr uint32_t SceneRectRows      = SceneProbeHeight;      // 112 行
constexpr uint32_t SceneRectBytes     = SceneRectColumns * SceneRectRows;
constexpr uint32_t SceneFrameDumpMax  = 300;

std::array<uint8_t, SceneRectBytes> scene_frame_cover = {};
std::unordered_map<uint32_t, uint32_t> scene_frame_sites = {};
uint32_t scene_frame_writes = 0;
uint32_t scene_frame_dumps  = 0;
std::FILE* scene_frame_file = nullptr;

// 内景画的源数据在 4AE4 段（GRAPH 解压缓冲）。逐帧记下绘制时用到的最小 /
// 最大 SI：不同内景图在缓冲里的起点不同，同一张图内则稳定，因此这组偏移
// 可以直接当作识别键。
constexpr uint16_t SceneImageSegment = 0x4AE4;

uint16_t scene_frame_si_min = 0xffff;
uint16_t scene_frame_si_max = 0;

// 内景画的底层写入循环全部落在 02CE 段（游戏常驻图形库）。16 位代码没有
// 可靠的帧指针，所以直接把栈顶 24 个字原样记下来，其中的返回地址可以
// 还原出调用链，找到真正传入图片编号的那一层。
constexpr uint16_t SceneCodeSegment = 0x02CE;

std::unordered_map<uint32_t, uint8_t> scene_stack_dumped = {};
uint32_t scene_stack_dumps = 0;

void dump_scene_stack(const uint16_t cs, const uint16_t ip)
{
	if (scene_stack_dumps >= 200) {
		return;
	}
	std::FILE* file = sea2_trace_fopen("sea2_scene_stack.txt",
	                             scene_stack_dumps == 0 ? "wt" : "at");
	if (!file) {
		return;
	}
	if (scene_stack_dumps == 0) {
		std::fprintf(file, "site regs stack(24 words)\n");
	}
	++scene_stack_dumps;
	const uint16_t stack_seg = SegValue(ss);
	const uint16_t stack_ptr = static_cast<uint16_t>(reg_sp);
	// 寄存器一并记下：绘制时 DS:SI 指向解压缓冲里的图，SI 的偏移就是这
	// 张图在 GRAPH 数据里的位置，可以直接当作识别用的资源编号。
	std::fprintf(file,
	             "%04X:%04X sp=%04X ss=%04X ds=%04X si=%04X es=%04X "
	             "di=%04X bp=%04X ax=%04X bx=%04X cx=%04X dx=%04X",
	             cs, ip, stack_ptr, stack_seg, SegValue(ds),
	             static_cast<uint16_t>(reg_si), SegValue(es),
	             static_cast<uint16_t>(reg_di), static_cast<uint16_t>(reg_bp),
	             static_cast<uint16_t>(reg_ax), static_cast<uint16_t>(reg_bx),
	             static_cast<uint16_t>(reg_cx),
	             static_cast<uint16_t>(reg_dx));
	for (int i = 0; i < 24; ++i) {
		std::fprintf(file, " %04X",
		             mem_readw(PhysicalMake(
		                     stack_seg,
		                     static_cast<uint16_t>(stack_ptr + i * 2))));
	}
	std::fprintf(file, "\n");
	std::fclose(file);
}

void scene_frame_reset()
{
	scene_frame_cover.fill(0);
	scene_frame_sites.clear();
	scene_frame_writes  = 0;
	scene_frame_si_min  = 0xffff;
	scene_frame_si_max  = 0;
}

void scene_frame_flush(const uint32_t frame)
{
	if (scene_frame_writes == 0) {
		return;
	}
	uint32_t covered = 0;
	for (const auto plane_bits : scene_frame_cover) {
		if (plane_bits) {
			++covered;
		}
	}
	const uint32_t writes = scene_frame_writes;
	const uint16_t si_min = scene_frame_si_min;
	const uint16_t si_max = scene_frame_si_max;
	std::vector<std::pair<uint32_t, uint32_t>> sites(scene_frame_sites.begin(),
	                                                 scene_frame_sites.end());
	scene_frame_reset();
	if (covered * 100 < SceneRectBytes * 95) {
		return;
	}
	if (!scene_frame_file) {
		scene_frame_file = sea2_trace_fopen("sea2_scene_frame.txt", "w");
		if (!scene_frame_file) {
			return;
		}
		std::fprintf(scene_frame_file, "frame covered writes sites\n");
	}
	if (scene_frame_dumps >= SceneFrameDumpMax) {
		return;
	}
	++scene_frame_dumps;
	std::sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) {
		return a.second > b.second;
	});
	std::fprintf(scene_frame_file,
	             "frame %u covered %u/%u writes %u si=%04X-%04X\n", frame,
	             covered, SceneRectBytes, writes, si_min, si_max);
	const size_t top = std::min<size_t>(sites.size(), 12);
	for (size_t i = 0; i < top; ++i) {
		std::fprintf(scene_frame_file, "  %04X:%04X %u\n",
		             static_cast<unsigned>(sites[i].first >> 16),
		             static_cast<unsigned>(sites[i].first & 0xffffu),
		             sites[i].second);
	}
	std::fflush(scene_frame_file);
}

// 由 VGA 页处理器逐字节调用。planar 偏移换算到 640x480 就是
// x_byte = offset % 80、y = offset / 80（一个 planar 字节 = 8 像素）。
void SEA2_HD_NoteVgaWrite(const uint32_t planar_offset, const uint8_t plane_mask,
                          const uint16_t cs, const uint16_t ip)
{
	if (!sea2_hd_vga_write_trace || planar_offset >= WindowWriteBytes) {
		return;
	}
	static bool first_write_logged = false;
	if (!first_write_logged) {
		first_write_logged = true;
	}
	if (!vga_write_dirty) {
		vga_write_order = blit_order;
		++vga_write_batch;
	}
	vga_write_planes[planar_offset] |= plane_mask;
	vga_write_dirty = true;

	// 内景小画探针：只统计落在这块矩形里的写入，并按写入点聚合。
	if (sea2_hd_string_trace && planar_offset >= SceneVgaOffsetMin &&
	    planar_offset <= SceneVgaOffsetMax) {
		const uint32_t site = (static_cast<uint32_t>(cs) << 16) | ip;
		auto& entry = scene_vga_sites[site];
		++entry.count;
		entry.min_offset = std::min(entry.min_offset, planar_offset);
		entry.max_offset = std::max(entry.max_offset, planar_offset);
		entry.planes |= plane_mask;
		if (++scene_vga_total >= scene_vga_flush_at) {
			dump_scene_vga_sites();
			scene_vga_flush_at += 2048;
		}
		// 逐帧覆盖图：矩形内每个字节记录被哪些平面写过。
		const uint32_t local = planar_offset - SceneVgaOffsetMin;
		const uint32_t row   = local / 80;
		const uint32_t col   = local % 80;
		if (row < SceneRectRows && col < SceneRectColumns) {
			scene_frame_cover[row * SceneRectColumns + col] |= plane_mask;
			++scene_frame_sites[site];
			++scene_frame_writes;
		}
		// 每个写入点只抓一次栈，用来还原调用链。
		if (cs == SceneCodeSegment) {
			if (SegValue(ds) == SceneImageSegment) {
				const uint16_t src = static_cast<uint16_t>(reg_si);
				scene_frame_si_min = std::min(scene_frame_si_min, src);
				scene_frame_si_max = std::max(scene_frame_si_max, src);
			}
			if (scene_stack_dumped.emplace(site, 1).second) {
				dump_scene_stack(cs, ip);
			}
		}
	}
}

// One-off survey of how a screen is painted: every generic blit is tallied per
// host frame and written out as one line when the frame ends. A screen painted
// as one big rectangle and a screen painted tile by tile therefore look
// completely different, which is the only thing this survey has to tell.
// Only used with `sea2_hd = trace`.
std::FILE* blit_seq_file          = nullptr;
uint32_t blit_seq_lines           = 0;
uint32_t blit_seq_frames          = 0;
uint32_t blit_seq_total           = 0;
std::unordered_map<uint32_t, uint32_t> blit_seq_shapes = {};
// String instructions are the other way a screen gets built: a tiled background
// is copied plane by plane with `rep movs`, and a whole picture with a single
// long one. Both cases are counted per frame so the two can be told apart even
// when neither blitter entry is involved.
uint32_t blit_seq_string_ops      = 0;
uint32_t blit_seq_string_bytes    = 0;
uint32_t blit_seq_string_es_min   = 0xffffffffu;
uint32_t blit_seq_string_es_max   = 0;
// A `rep movs` that ran out of cycles is entered again with a smaller CX, so
// only the largest count seen at one site during a frame is added up.
std::unordered_map<uint32_t, uint32_t> blit_seq_string_max = {};
std::chrono::steady_clock::time_point blit_seq_clock_start = {};
constexpr uint32_t BlitSeqMaxLines = 200000;
constexpr uint32_t BlitSeqFullScreenArea = 320u * 200u;

void blit_seq(const char* format, ...)
{
	if (!sea2_hd_string_trace || blit_seq_lines >= BlitSeqMaxLines) {
		return;
	}
	if (!blit_seq_file) {
		blit_seq_file = sea2_trace_fopen("sea2_blit_seq.txt", "w");
		if (!blit_seq_file) {
			return;
		}
	}
	va_list args;
	va_start(args, format);
	std::vfprintf(blit_seq_file, format, args);
	va_end(args);
	std::fputc('\n', blit_seq_file);
	++blit_seq_lines;
	if ((blit_seq_lines & 0x3ff) == 0) {
		std::fflush(blit_seq_file);
	}
}

void blit_seq_add(uint16_t width, uint16_t height)
{
	if (!sea2_hd_string_trace) {
		return;
	}
	++blit_seq_total;
	++blit_seq_shapes[(static_cast<uint32_t>(width) << 16) | height];
}

// Runs once per host frame, before the next one is painted. Only the shapes
// that make up the frame are listed, most frequent first, so a 16x16 tile grid
// is immediately recognisable and a single 640x480 rectangle even more so.
// Frames that painted nothing are skipped, which keeps the log small; a screen
// that is only painted once still shows up in exactly the frame it appears.
void blit_seq_flush_frame()
{
	if (!sea2_hd_string_trace) {
		return;
	}
	if (blit_seq_total == 0 && blit_seq_string_ops == 0) {
		return;
	}
	const uint32_t total = blit_seq_total;
	blit_seq_total       = 0;

	std::vector<std::pair<uint32_t, uint32_t>> shapes;
	shapes.reserve(blit_seq_shapes.size());
	for (const auto& entry : blit_seq_shapes) {
		shapes.emplace_back(entry.second, entry.first);
	}
	blit_seq_shapes.clear();
	std::sort(shapes.begin(), shapes.end(),
	          [](const auto& a, const auto& b) { return a.first > b.first; });

	bool full_screen = false;
	std::string text;
	char item[64] = {};
	size_t listed = 0;
	for (const auto& entry : shapes) {
		const uint16_t w = static_cast<uint16_t>(entry.second >> 16);
		const uint16_t h = static_cast<uint16_t>(entry.second & 0xffff);
		if (static_cast<uint32_t>(w) * h >= BlitSeqFullScreenArea) {
			full_screen = true;
		}
		if (listed >= 14) {
			continue;
		}
		++listed;
		snprintf(item, sizeof(item), "%s%ux%u:%u",
		         text.empty() ? "" : ",", w, h, entry.first);
		text += item;
	}

	std::string es_text = "-";
	if (blit_seq_string_ops != 0) {
		snprintf(item, sizeof(item), "%05x-%05x",
		         static_cast<unsigned>(blit_seq_string_es_min),
		         static_cast<unsigned>(blit_seq_string_es_max));
		es_text = item;
	}

	const auto now = std::chrono::steady_clock::now();
	if (blit_seq_clock_start == std::chrono::steady_clock::time_point{}) {
		blit_seq_clock_start = now;
	}
	const double elapsed =
	        std::chrono::duration<double>(now - blit_seq_clock_start).count();

	blit_seq("FH f=%u t=%.1f n=%u fs=%u so=%u sb=%u es=%s s=%s",
	         blit_seq_frames, elapsed, total, full_screen ? 1 : 0,
	         blit_seq_string_ops, blit_seq_string_bytes, es_text.c_str(),
	         text.c_str());

	blit_seq_string_ops    = 0;
	blit_seq_string_bytes  = 0;
	blit_seq_string_es_min = 0xffffffffu;
	blit_seq_string_es_max = 0;
	blit_seq_string_max.clear();
}

void SEA2_HD_TraceGlyphSite(const uint16_t cs, const uint16_t ip)
{
	size_t slot = (static_cast<size_t>(cs) * 13u + static_cast<size_t>(ip) * 149u) %
	              GlyphSiteTableSize;
	for (size_t probe = 0; probe < GlyphSiteTableSize; ++probe) {
		auto& entry = glyph_site_table[slot];
		if (!entry.used) {
			entry.used = true;
			entry.cs = cs;
			entry.ip = ip;
			entry.count = 0;
		}
		if (entry.cs == cs && entry.ip == ip) {
			++entry.count;
			return;
		}
		slot = (slot + 1) % GlyphSiteTableSize;
	}
}

void SEA2_HD_TraceStringOp(const uint16_t cs, const uint16_t ip, const uint16_t ds,
                           const uint16_t si, const uint16_t es, const uint16_t di,
                           const uint16_t cx, const uint8_t opcode)
{
	// Only the instructions that write to ES:DI can build a screen, so just
	// those are tallied per frame, together with where they write.
	if (opcode == 0xa4 || opcode == 0xa5 || opcode == 0xaa || opcode == 0xab) {
		const uint32_t bytes = static_cast<uint32_t>(cx) *
		                       ((opcode == 0xa5 || opcode == 0xab) ? 2u : 1u);
		const uint32_t phys = (static_cast<uint32_t>(es) << 4) + di;
		++blit_seq_string_ops;
		blit_seq_string_es_min = std::min(blit_seq_string_es_min, phys);
		blit_seq_string_es_max = std::max(blit_seq_string_es_max, phys);
		const uint32_t key = (static_cast<uint32_t>(cs) << 16) | ip;
		uint32_t& seen    = blit_seq_string_max[key];
		if (bytes > seen) {
			blit_seq_string_bytes += bytes - seen;
			seen = bytes;
		}
	}

	size_t slot = (static_cast<size_t>(cs) * 31u + static_cast<size_t>(ip) * 7u +
	               static_cast<size_t>(ds) * 3u + static_cast<size_t>(es)) %
	              StringOpTableSize;
	for (size_t probe = 0; probe < StringOpTableSize; ++probe) {
		auto& entry = string_op_table[slot];
		if (!entry.used) {
			entry.used = true;
			entry.cs = cs;
			entry.ip = ip;
			entry.ds = ds;
			entry.es = es;
			entry.opcode = opcode;
			entry.count = 0;
			entry.min_si = 0xffffffff;
			entry.max_si = 0;
			entry.min_di = 0xffffffff;
			entry.max_di = 0;
		}
		if (entry.cs == cs && entry.ip == ip && entry.ds == ds &&
		    entry.es == es) {
			++entry.count;
			entry.min_si = std::min(entry.min_si, static_cast<uint32_t>(si));
			entry.max_si = std::max(entry.max_si, static_cast<uint32_t>(si));
			entry.min_di = std::min(entry.min_di, static_cast<uint32_t>(di));
			entry.max_di = std::max(entry.max_di, static_cast<uint32_t>(di));
			if (++string_op_total >= StringOpDumpEveryOps) {
				string_op_total = 0;
				SEA2_HD_DumpStringTrace();
			}
			return;
		}
		slot = (slot + 1) % StringOpTableSize;
	}
}

void SEA2_HD_TraceBlit(const uint16_t ds, const uint16_t src, const uint16_t x,
                       const uint16_t y, const uint16_t width,
                       const uint16_t height, const uint16_t planes)
{
	blit_seq_add(width, height);

	size_t slot = (static_cast<size_t>(width) * 37u +
	               static_cast<size_t>(height) * 101u) %
	              BlitShapeTableSize;
	for (size_t probe = 0; probe < BlitShapeTableSize; ++probe) {
		auto& entry = blit_shape_table[slot];
		if (!entry.used) {
			entry = {};
			entry.used = true;
			entry.width = width;
			entry.height = height;
			entry.ds = ds;
		}
		if (entry.width == width && entry.height == height) {
			++entry.count;
			entry.min_src = std::min(entry.min_src, src);
			entry.max_src = std::max(entry.max_src, src);
			entry.min_x = std::min(entry.min_x, x);
			entry.max_x = std::max(entry.max_x, x);
			entry.min_y = std::min(entry.min_y, y);
			entry.max_y = std::max(entry.max_y, y);
			break;
		}
		slot = (slot + 1) % BlitShapeTableSize;
	}

	if (width != 2 || height != 16) {
		return;
	}
	slot = (static_cast<size_t>(ds) * 131u + static_cast<size_t>(src) * 3u) %
	       GlyphBlitTableSize;
	for (size_t probe = 0; probe < GlyphBlitTableSize; ++probe) {
		auto& entry = glyph_blit_table[slot];
		if (!entry.used) {
			entry.used = true;
			entry.ds = ds;
			entry.src = src;
			entry.count = 0;
			entry.min_x = 0xffff;
			entry.max_x = 0;
			entry.min_y = 0xffff;
			entry.max_y = 0;
		}
		if (entry.ds == ds && entry.src == src) {
			++entry.count;
			entry.min_x = std::min(entry.min_x, x);
			entry.max_x = std::max(entry.max_x, x);
			entry.min_y = std::min(entry.min_y, y);
			entry.max_y = std::max(entry.max_y, y);
			if (++glyph_blit_total >= StringOpDumpEveryOps) {
				glyph_blit_total = 0;
				SEA2_HD_DumpStringTrace();
			}
			return;
		}
		slot = (slot + 1) % GlyphBlitTableSize;
	}
}

void SEA2_HD_ScanFont()
{
	static std::array<bool, FontSignatureCount> reported = {};
	static uint32_t scan_count = 0;

	bool all_found = true;
	for (const auto found : reported) {
		if (!found) {
			all_found = false;
			break;
		}
	}
	if (all_found || scan_count >= 60) {
		return;
	}
	++scan_count;

	constexpr uint32_t Limit = 0x100000;
	for (uint32_t phys = 0; phys + 32 < Limit; phys += 2) {
		const uint8_t first = mem_readb(phys);
		for (size_t i = 0; i < FontSignatureCount; ++i) {
			if (reported[i] || first != font_signatures[i].bytes[0]) {
				continue;
			}
			size_t k = 1;
			for (; k < 32; ++k) {
				if (mem_readb(phys + k) != font_signatures[i].bytes[k]) {
					break;
				}
			}
			if (k != 32) {
				continue;
			}
			reported[i] = true;
			LOG_MSG("SEA2HD: font glyph %u at phys=%05X (seg=%04X off=%04X)",
			        font_signatures[i].glyph, phys, phys >> 4, phys & 0xf);
			if (std::FILE* file = sea2_trace_fopen("sea2_font_scan.txt", "at")) {
				std::fprintf(file, "glyph=%u phys=%05X seg=%04X off=%04X\n",
				             font_signatures[i].glyph, phys, phys >> 4,
				             phys & 0xf);
				std::fclose(file);
			}
		}
	}
}

void SEA2_HD_TraceDosOpen(const char* name, const uint16_t handle,
                          const uint16_t cs, const uint16_t ip,
                          const uint16_t name_ds, const uint16_t name_dx)
{
	if ((!sea2_hd_string_trace && !hd_enabled) || !name) {
		return;
	}
	// Track the font file handle so every one of its reads gets logged,
	// including 32-byte on-demand glyph reads.
	std::string lower{name};
	std::transform(lower.begin(), lower.end(), lower.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (lower.find("1.pat") != std::string::npos) {
		sea2_font_handle = handle;
	}
	sea2_dos_names[handle] = lower;
	if (!sea2_hd_string_trace) {
		return;
	}
	if (std::FILE* file = sea2_trace_fopen("sea2_dos_trace.txt", "at")) {
		std::fprintf(file, "open handle=%04X name=%s\n", handle, name);
		std::fclose(file);
	}
}

void SEA2_HD_TraceDosRead(const uint16_t ds, const uint16_t dx,
                          const uint16_t len, const uint16_t handle,
                          const uint32_t file_offset, const uint16_t cs,
                          const uint16_t ip)
{
	if (!sea2_hd_string_trace && !hd_enabled) {
		return;
	}
	if (len < 16) {
		return;
	}
	if (handle != sea2_font_handle) {
		return;
	}
	if (len == 28) {
		// 1.PAT stores glyphs in 512-byte sectors: 18 glyphs of 28 bytes
		// followed by 8 bytes of zero padding. There is no file header, so
		// the glyph index is (sector * 18) + (offset % 512) / 28.
		constexpr uint32_t SectorSize      = 512;
		constexpr uint32_t GlyphsPerSector = 18;
		constexpr uint32_t GlyphRecordSize = 28;
		const uint32_t sector = file_offset / SectorSize;
		const uint32_t within = file_offset % SectorSize;
		if (within < GlyphsPerSector * GlyphRecordSize &&
		    within % GlyphRecordSize == 0) {
			const uint32_t record = sector * GlyphsPerSector +
			                        within / GlyphRecordSize;
			const bool is_symbol = record <
			        static_cast<uint32_t>(SymbolFirstRecord + SymbolRecordCount);
			const bool is_han = record >= sea2_glyph_map::FirstRecord &&
			        record < sea2_glyph_map::FirstRecord +
			                        sea2_glyph_map::RecordCount;
			if (is_symbol || is_han) {
				// The next text blit consumes this record.
				pending_glyph_record = static_cast<uint16_t>(record);
				// The transfer already landed in DOS memory, so the
				// bitmap can be indexed by content.
				if (hd_enabled) {
					std::array<uint8_t, TextGlyphBytes> bitmap = {};
					for (int i = 0; i < TextGlyphBytes; ++i) {
						bitmap[i] = mem_readb(PhysicalMake(
						        ds, static_cast<uint16_t>(dx + i)));
					}
					index_glyph_bitmap(static_cast<uint16_t>(record),
					                   bitmap.data());
					static int symbol_reads_logged = 0;
					if (is_symbol && symbol_reads_logged < 500) {
						++symbol_reads_logged;
					}
				}
				if (sea2_hd_string_trace && (is_symbol || is_han)) {
					// Log each distinct record once.
					static std::unordered_map<uint16_t, bool> seen_symbol = {};
					static std::array<bool, sea2_glyph_map::RecordCount> seen = {};
					const bool already_seen = is_han
					        ? seen[record - sea2_glyph_map::FirstRecord]
					        : seen_symbol[static_cast<uint16_t>(record)];
					if (!already_seen) {
						if (is_han) {
							seen[record - sea2_glyph_map::FirstRecord] = true;
						} else {
							seen_symbol[static_cast<uint16_t>(record)] = true;
						}
						if (std::FILE* file = sea2_trace_fopen("sea2_glyph_reads.txt", "at")) {
							std::fprintf(file,
							             "%s record=%u\n",
							             is_symbol ? "SYM" : "HAN",
							             static_cast<unsigned>(record));
							std::fclose(file);
						}
					}
				}
			}
		}
		if (!sea2_hd_string_trace) {
			return;
		}
		if (sea2_hd_trace_loadseg != 0) {
			sea2_hd_glyph_watch = 600;
		}
		const uint16_t ss_seg = SegValue(ss);
		const uint16_t sp = static_cast<uint16_t>(reg_esp);
		if (sea2_hd_trace_loadseg != 0 &&
		    stack_sample_total < StackSampleCount) {
			auto& sample = stack_samples[stack_sample_total++];
			sample.ss = ss_seg;
			sample.sp = sp;
			sample.ax = reg_ax;
			sample.bx = reg_bx;
			sample.cx = reg_cx;
			sample.dx = reg_dx;
			sample.ds = ds;
			for (size_t i = 0; i < sample.words.size(); ++i) {
				sample.words[i] = mem_readw(PhysicalMake(
				        ss_seg, static_cast<uint16_t>(sp + 2 * i)));
			}
			// The return address sits at sp+8; record the surrounding bytes
			// now, while they still hold the caller's code.
			const uint16_t ret_ip_now = sample.words[4];
			const uint16_t ret_cs_now = sample.words[5];
			for (size_t i = 0; i < 32; ++i) {
				const auto address = PhysicalMake(
				        ret_cs_now,
				        static_cast<uint16_t>(ret_ip_now - 8 + i));
				caller_bytes[stack_sample_total - 1][i] =
				        mem_readb(address);
			}
		}
		// The INT 21h frame holds the caller's IP/CS at the top of the stack.
		const uint16_t ret_ip =
		        mem_readw(PhysicalMake(ss_seg, static_cast<uint16_t>(sp + 8)));
		const uint16_t ret_cs =
		        mem_readw(PhysicalMake(ss_seg, static_cast<uint16_t>(sp + 10)));
		size_t slot = (static_cast<size_t>(ret_cs) * 7u +
		               static_cast<size_t>(ret_ip) * 173u) %
		              GlyphCallerTableSize;
		for (size_t probe = 0; probe < GlyphCallerTableSize; ++probe) {
			auto& entry = glyph_caller_table[slot];
			if (!entry.used) {
				entry.used = true;
				entry.cs = ret_cs;
				entry.ip = ret_ip;
				entry.count = 0;
			}
			if (entry.cs == ret_cs && entry.ip == ret_ip) {
				++entry.count;
				break;
			}
			slot = (slot + 1) % GlyphCallerTableSize;
		}
	}
	if (sea2_hd_string_trace) {
		if (std::FILE* file = sea2_trace_fopen("sea2_dos_trace.txt", "at")) {
			std::fprintf(file, "read handle=%04X ds=%04X dx=%04X len=%u\n",
			             handle, ds, dx, len);
			std::fclose(file);
		}
	}
}

void SEA2_HD_TraceInt21Ring(const uint16_t ss_seg, const uint16_t sp,
                            const uint32_t* history, const unsigned count)
{
	if (!sea2_hd_string_trace) {
		return;
	}
	if (reg_cx != 28 || reg_bx != sea2_font_handle) {
		return;
	}
	// OPEN.EXE draws text with its own copy of the engine; only MAIN.EXE is
	// in scope here, so ignore samples taken while the intro program runs.
	if (sea2_hd_trace_loadseg == 0) {
		return;
	}
	if (int21_sample_total >= Int21SampleCount) {
		return;
	}
	auto& sample = int21_samples[int21_sample_total++];
	sample.ss = ss_seg;
	sample.sp = sp;
	sample.bx = reg_bx;
	sample.cx = reg_cx;
	sample.dx = reg_dx;
	const auto limit = std::min<unsigned>(count, sample.history.size());
	for (unsigned i = 0; i < limit; ++i) {
		sample.history[i] = history[i];
	}
}

// The text renderer converts each Big5 code into a 1-based 1.PAT record
// before it loads the glyph, so the record is known before the blitter runs.
// Capturing it there removes any need to recognise the bitmap later.
void SEA2_HD_NotifyGlyphRecord(const uint16_t record1)
{
	if (!hd_enabled || record1 == 0) {
		return;
	}
	const uint16_t record = static_cast<uint16_t>(record1 - 1);
	const bool is_symbol = record < SymbolFirstRecord + SymbolRecordCount;
	const bool is_han = record >= sea2_glyph_map::FirstRecord &&
	            record < sea2_glyph_map::FirstRecord +
	                             sea2_glyph_map::RecordCount;
	if (!is_symbol && !is_han) {
		return;
	}
	pending_glyph_record = record;
}

// 内景小画探针：精确命中该矩形、或大到足以完整覆盖它的整屏重绘，都把
// 调用者的返回地址记下来，用来定位游戏里真正绘制内景画的代码入口。
std::FILE* scene_blit_file = nullptr;
uint32_t scene_blit_lines  = 0;
std::unordered_map<uint32_t, uint32_t> scene_blit_sites = {};

void scene_blit_log(const char* kind, const uint16_t ret_cs,
                    const uint16_t ret_ip, const uint16_t x, const uint16_t y,
                    const uint16_t width, const uint16_t height,
                    const uint16_t source_seg, const uint16_t source)
{
	if (!scene_blit_file) {
		scene_blit_file = sea2_trace_fopen("sea2_scene_blit.txt", "w");
		if (!scene_blit_file) {
			return;
		}
		std::fprintf(scene_blit_file,
		             "kind frame ret x y w h src n ax bx cx dx si di ds es\n");
	}
	if (scene_blit_lines >= SceneProbeMaxLines) {
		return;
	}
	// 同一个返回地址反复出现，说明它就是稳定的绘制调用点；n 是出现次数。
	const uint32_t site = (static_cast<uint32_t>(ret_cs) << 16) | ret_ip;
	const uint32_t seen = ++scene_blit_sites[site];
	std::fprintf(scene_blit_file,
	             "%s %u %04X:%04X %u %u %u %u %04X:%04X %u "
	             "%04X %04X %04X %04X %04X %04X %04X %04X\n",
	             kind, blit_seq_frames, ret_cs, ret_ip, x, y, width, height,
	             source_seg, source, seen, reg_ax, reg_bx, reg_cx, reg_dx,
	             reg_si, reg_di, SegValue(ds), SegValue(es));
	++scene_blit_lines;
	if ((scene_blit_lines & 0x3f) == 0) {
		std::fflush(scene_blit_file);
	}
}

void SEA2_HD_TraceBlitterEntry(const uint16_t ip)
{
	if ((!sea2_hd_string_trace && !hd_enabled) || sea2_hd_trace_loadseg == 0) {
		return;
	}
	if (ip != BlitterEntryA && ip != BlitterEntryB) {
		return;
	}
	// Only the text renderer calls through DS:0x8A78; its return address is
	// 0x4842, right after the indirect far call.
	const uint16_t sp = static_cast<uint16_t>(reg_esp);
	const uint16_t ss_seg = SegValue(ss);
	const uint16_t ret_ip = mem_readw(PhysicalMake(ss_seg, sp));
	const uint16_t ret_cs = mem_readw(
	        PhysicalMake(ss_seg, static_cast<uint16_t>(sp + 2)));
	const bool text_caller =
	        ret_ip == 0x4842 && ret_cs == sea2_hd_trace_loadseg;

	if (sea2_hd_string_trace) {
		// Arguments sit above the return address because the hook runs before
		// the prologue's `push bp`. The 2x14 glyph blits are already described
		// by the text pipeline, so only the others are worth a line here.
		const uint16_t sx = mem_readw(PhysicalMake(ss_seg, sp + 4));
		const uint16_t sy = mem_readw(PhysicalMake(ss_seg, sp + 6));
		const uint16_t sw = mem_readw(PhysicalMake(ss_seg, sp + 8));
		const uint16_t sh = mem_readw(PhysicalMake(ss_seg, sp + 10));
		if (sw != 2 || sh != 14) {
			blit_seq_add(sw, sh);
		}
		// 内景小画探针：精确命中内景画矩形，或能完整盖住它的大块重绘
		// （整屏图），都把调用者返回地址与参数落盘，供定位绘制入口。
		// blitter 的 x/width 可能是 VGA 字节坐标：104 像素 = 13 字节，
		// 136 像素 = 17 字节。两种单位都认，避免再跑一轮。
		const auto covers = [](const uint32_t bx, const uint32_t by,
		                       const uint32_t bw, const uint32_t bh,
		                       const uint32_t px, const uint32_t py,
		                       const uint32_t pw, const uint32_t ph) {
			return bx <= px && by <= py && bx + bw >= px + pw &&
			       by + bh >= py + ph;
		};
		const bool scene_exact =
		        (sx == SceneProbeX && sy == SceneProbeY &&
		         sw == SceneProbeWidth && sh == SceneProbeHeight) ||
		        (sx == SceneProbeX / 8 && sy == SceneProbeY &&
		         sw == SceneProbeWidth / 8 && sh == SceneProbeHeight);
		const bool scene_cover =
		        !scene_exact &&
		        (covers(sx, sy, sw, sh, SceneProbeX, SceneProbeY,
		                SceneProbeWidth, SceneProbeHeight) ||
		         covers(sx, sy, sw, sh, SceneProbeX / 8, SceneProbeY,
		                SceneProbeWidth / 8, SceneProbeHeight));
		if (scene_exact || scene_cover) {
			const uint16_t scene_src_seg =
			        mem_readw(PhysicalMake(ss_seg, sp + 12));
			const uint16_t scene_src = mem_readw(PhysicalMake(ss_seg, sp + 14));
			scene_blit_log(scene_exact ? "exact" : "cover", ret_cs, ret_ip, sx,
			               sy, sw, sh, scene_src_seg, scene_src);
		}
	}

	if (hd_enabled) {
		// Arguments sit above the return address because the hook runs
		// before the prologue's `push bp`.
		const uint16_t x = mem_readw(PhysicalMake(ss_seg, sp + 4));
		const uint16_t y = mem_readw(PhysicalMake(ss_seg, sp + 6));
		const uint16_t width = mem_readw(PhysicalMake(ss_seg, sp + 8));
		const uint16_t height = mem_readw(PhysicalMake(ss_seg, sp + 10));
		const uint16_t source_seg = mem_readw(PhysicalMake(ss_seg, sp + 12));
		const uint16_t source = mem_readw(PhysicalMake(ss_seg, sp + 14));
		// 每一次 blit 都拿一个递增的次序，数字格记住自己被画时的次序；之后画
		// 的整块美术就一定是压在它上面的。
		++blit_order;
		record_cover_rect(x, y, width, height);
		if (width == 2 && height == 14) {
			const uint16_t ds_seg = SegValue(ds);
			std::array<uint8_t, TextGlyphBytes> bitmap = {};
			for (int i = 0; i < TextGlyphBytes; ++i) {
				bitmap[i] = mem_readb(PhysicalMake(
				        ds_seg, static_cast<uint16_t>(source + i)));
			}
			// The renderer announces the record before every wide glyph, so
			// the blit only has to consume it. The bitmap lookup stays as a
			// fallback for any path that does not go through the mapper, and it
			// also covers the name entry screen, whose glyphs come from 2.PAT
			// and were never announced through the 1.PAT mapper.
			const uint16_t announced_record = pending_glyph_record;
			const bool announced = announced_record != 0;
			pending_glyph_record = 0;
			uint16_t record = lookup_glyph_bitmap(bitmap.data());
			if (record == 0) {
				record = lookup_font2_bitmap(bitmap.data());
			}
			const auto cell_record = record != 0 ? record : announced_record;
			// The shape the renderer used is taken from the font itself when
			// the record is known, so a blit whose source pointer could not be
			// read still leaves a usable reference behind.
			GlyphMask cell_mask = {};
			std::memcpy(cell_mask.data(), bitmap.data(), TextGlyphBytes);
			const auto mask_it = record_masks.find(cell_record);
			if (cell_record != 0 && mask_it != record_masks.end()) {
				cell_mask = mask_it->second;
			}
			// Registering the cell is the only thing this hook does for HD:
			// the glyph itself is identified again from the framebuffer on
			// every composited frame.
			if (!is_blank_glyph_bitmap(bitmap.data()) &&
			    (announced || record != 0 || text_caller)) {
				register_text_cell(static_cast<uint16_t>(x * 8), y,
				                   cell_record, cell_mask);
				const bool symbol_cell =
				        cell_record != 0 &&
				        cell_record < sea2_glyph_map::FirstRecord;
				static int symbol_blits_logged = 0;
				if (symbol_cell && symbol_blits_logged < 500) {
					++symbol_blits_logged;
				}
			}
			if (record == 0 && text_caller) {
				++glyph_miss_total;
				if (glyph_miss_total <= 200) {
				}
			}
		} else if (width == 1 && height == 16) {
			// The ASCII renderer builds the glyph on its own stack: the
			// arguments name that segment, not DS. The bitmap is the 8x8
			// BIOS glyph with every row doubled, which is enough to name a
			// digit even though the game keeps no font table of its own.
			std::array<uint8_t, AsciiGlyphBytes> bitmap = {};
			auto read_ascii = [&](const uint16_t seg) {
				for (int i = 0; i < AsciiGlyphBytes; ++i) {
					bitmap[i] = mem_readb(PhysicalMake(
					        seg, static_cast<uint16_t>(source + i)));
				}
			};
			// The expanded glyph lives in the caller's frame, so the segment
			// is the stack one. It is probed as well in case the argument is
			// not a segment at all, and DS remains the last resort.
			int code = -1;
			const uint16_t candidates[] = {source_seg,
			                               ss_seg,
			                               static_cast<uint16_t>(SegValue(ds))};
			for (const auto seg : candidates) {
				if (seg == 0) {
					continue;
				}
				read_ascii(seg);
				code = ascii_from_bitmap(bitmap.data());
				if (code >= 0) {
					break;
				}
			}
			if (code >= 0 && code >= AsciiTileFor &&
			    code < AsciiTileFor + AsciiPrintableCount) {
				register_ascii_cell(static_cast<uint16_t>(x * 8), y,
				                    static_cast<uint8_t>(code));
			}
		}
	}
	if (!sea2_hd_string_trace || !text_caller) {
		return;
	}
	++blitter_entry_total;
	if (blitter_sample_total >= BlitterSampleCount) {
		return;
	}
	auto& s = blitter_samples[blitter_sample_total++];
	s.ip = ip;
	s.bp = static_cast<uint16_t>(reg_ebp);
	s.ax = reg_ax;
	s.bx = reg_bx;
	s.cx = reg_cx;
	s.dx = reg_dx;
	s.si = reg_si;
	s.di = reg_di;
	s.es = SegValue(es);
	s.ds = SegValue(ds);
	// The hook runs before the prologue's `push bp`, so the arguments still
	// sit above the return address: [sp+4] is the first parameter.
	for (size_t i = 0; i < s.args.size(); ++i) {
		s.args[i] = mem_readw(PhysicalMake(
		        ss_seg, static_cast<uint16_t>(sp + 4 + 2 * i)));
	}
	const uint16_t src = s.args[5];
	for (size_t i = 0; i < s.glyph.size(); ++i) {
		s.glyph[i] = mem_readb(PhysicalMake(
		        s.ds, static_cast<uint16_t>(src + i)));
	}
}

void SEA2_HD_TraceInt16(const uint16_t cs, const uint16_t ip, const uint8_t ah,
                        const uint16_t ax)
{
	if (!sea2_hd_string_trace || sea2_hd_trace_loadseg == 0) {
		return;
	}
	++key_site_total;
	size_t slot = (static_cast<size_t>(cs) * 7u +
	               static_cast<size_t>(ip) * 173u) %
	              KeySiteTableSize;
	for (size_t probe = 0; probe < KeySiteTableSize; ++probe) {
		auto& entry = key_site_table[slot];
		if (!entry.used) {
			entry.used = true;
			entry.cs = cs;
			entry.ip = ip;
			entry.count = 0;
		}
		if (entry.cs == cs && entry.ip == ip) {
			++entry.count;
			entry.last_ah = ah;
			entry.last_ax = ax;
			break;
		}
		slot = (slot + 1) % KeySiteTableSize;
	}
}

void SEA2_HD_TraceDosCall(const uint16_t cs, const uint16_t ip, const uint8_t ah)
{
	if (!sea2_hd_string_trace || sea2_hd_trace_loadseg == 0) {
		return;
	}
	++dos_call_total;
	size_t slot = (static_cast<size_t>(cs) * 7u +
	               static_cast<size_t>(ip) * 173u +
	               static_cast<size_t>(ah) * 31u) %
	              DosCallTableSize;
	for (size_t probe = 0; probe < DosCallTableSize; ++probe) {
		auto& entry = dos_call_table[slot];
		if (!entry.used) {
			entry.used = true;
			entry.cs = cs;
			entry.ip = ip;
			entry.ah = ah;
			entry.count = 0;
		}
		if (entry.cs == cs && entry.ip == ip && entry.ah == ah) {
			++entry.count;
			break;
		}
		slot = (slot + 1) % DosCallTableSize;
	}
}

void SEA2_HD_ProfileIp(const uint16_t cs, const uint16_t ip)
{
	if (!sea2_hd_string_trace || sea2_hd_trace_loadseg == 0) {
		return;
	}
	++hot_site_total;
	size_t slot = (static_cast<size_t>(cs) * 7u +
	               static_cast<size_t>(ip) * 173u) %
	              HotSiteTableSize;
	for (size_t probe = 0; probe < HotSiteTableSize; ++probe) {
		auto& entry = hot_site_table[slot];
		if (!entry.used) {
			entry.used = true;
			entry.cs = cs;
			entry.ip = ip;
			entry.count = 0;
		}
		if (entry.cs == cs && entry.ip == ip) {
			++entry.count;
			break;
		}
		slot = (slot + 1) % HotSiteTableSize;
	}
}

void SEA2_HD_TraceEntry(const uint16_t cs, const uint16_t ip, const uint16_t ss,
                        const uint16_t sp, const uint16_t* words,
                        const unsigned count)
{
	if (!sea2_hd_string_trace || sea2_hd_trace_loadseg == 0) {
		return;
	}
	if (entry_sample_total >= EntrySampleCount) {
		return;
	}
	auto& sample = entry_samples[entry_sample_total++];
	sample.cs = cs;
	sample.ip = ip;
	sample.ss = ss;
	sample.sp = sp;
	const auto limit = std::min<unsigned>(count, sample.words.size());
	for (unsigned i = 0; i < limit; ++i) {
		sample.words[i] = words[i];
	}
}

void SEA2_HD_DumpStringTrace()
{
	std::FILE* file = sea2_trace_fopen("sea2_string_trace.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file, "cs:ip ds es op count min_si max_si span min_di max_di\n");
	for (const auto& entry : string_op_table) {
		if (!entry.used || entry.count == 0) {
			continue;
		}
		const uint32_t span = entry.max_si - entry.min_si;
		std::fprintf(file,
		             "%04X:%04X %04X %04X %02X %u %04X %04X %u %04X %04X\n",
		             entry.cs, entry.ip, entry.ds, entry.es, entry.opcode,
		             entry.count, entry.min_si, entry.max_si, span,
		             entry.min_di, entry.max_di);
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_glyph_trace.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file, "ds src count min_x max_x min_y max_y\n");
	for (const auto& entry : glyph_blit_table) {
		if (!entry.used || entry.count == 0) {
			continue;
		}
		std::fprintf(file, "%04X %04X %u %u %u %u %u\n", entry.ds, entry.src,
		             entry.count, entry.min_x, entry.max_x, entry.min_y,
		             entry.max_y);
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_blit_trace.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file,
	             "w h count ds min_src max_src min_x max_x min_y max_y\n");
	for (const auto& entry : blit_shape_table) {
		if (!entry.used || entry.count == 0) {
			continue;
		}
		std::fprintf(file, "%u %u %u %04X %04X %04X %u %u %u %u\n",
		             entry.width, entry.height, entry.count, entry.ds,
		             entry.min_src, entry.max_src, entry.min_x, entry.max_x,
		             entry.min_y, entry.max_y);
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_glyph_sites.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file, "cs:ip count\n");
	std::vector<std::pair<uint32_t, std::pair<uint16_t, uint16_t>>> sites;
	for (const auto& entry : glyph_site_table) {
		if (entry.used && entry.count > 0) {
			sites.emplace_back(entry.count, std::make_pair(entry.cs, entry.ip));
		}
	}
	std::sort(sites.begin(), sites.end(),
	          [](const auto& a, const auto& b) { return a.first > b.first; });
	for (const auto& site : sites) {
		std::fprintf(file, "%04X:%04X %u\n", site.second.first,
		             site.second.second, site.first);
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_glyph_callers.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file, "ret_cs:ret_ip count\n");
	std::vector<std::pair<uint32_t, std::pair<uint16_t, uint16_t>>> callers;
	for (const auto& entry : glyph_caller_table) {
		if (entry.used && entry.count > 0) {
			callers.emplace_back(entry.count,
			                     std::make_pair(entry.cs, entry.ip));
		}
	}
	std::sort(callers.begin(), callers.end(),
	          [](const auto& a, const auto& b) { return a.first > b.first; });
	for (const auto& c : callers) {
		std::fprintf(file, "%04X:%04X %u\n", c.second.first, c.second.second,
		             c.first);
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_glyph_stack.txt", "wt");
	if (!file) {
		return;
	}
	for (size_t i = 0; i < stack_sample_total; ++i) {
		const auto& s = stack_samples[i];
		std::fprintf(file,
		             "ss=%04X sp=%04X ax=%04X bx=%04X cx=%04X dx=%04X ds=%04X "
		             "stack:",
		             s.ss, s.sp, s.ax, s.bx, s.cx, s.dx, s.ds);
		for (const auto w : s.words) {
			std::fprintf(file, " %04X", w);
		}
		std::fprintf(file, "\n");
	}
	std::fclose(file);

	// Dump the bytes that live at the reported caller address, so the mapping
	// between the on-disk image and the runtime code can be checked directly.
	file = sea2_trace_fopen("sea2_glyph_caller_code.txt", "wt");
	if (!file) {
		return;
	}
	{
		std::vector<std::pair<uint16_t, uint16_t>> seen;
		for (size_t i = 0; i < stack_sample_total; ++i) {
			const auto cs = stack_samples[i].words[5];
			const auto ip = stack_samples[i].words[4];
			const auto key = std::make_pair(cs, ip);
			if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
				continue;
			}
			seen.push_back(key);
			std::fprintf(file, "caller %04X:%04X\n", cs, ip);
			for (int row = -0x80; row < 0x180; row += 16) {
				const auto off = static_cast<uint16_t>(ip + row);
				std::fprintf(file, "%04X:", off);
				for (int col = 0; col < 16; ++col) {
					const auto byte = mem_readb(PhysicalMake(
					        cs, static_cast<uint16_t>(off + col)));
					std::fprintf(file, " %02X", byte);
				}
				std::fprintf(file, "\n");
			}
		}
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_caller_at_read.txt", "wt");
	if (!file) {
		return;
	}
	for (size_t i = 0; i < stack_sample_total; ++i) {
		std::fprintf(file, "sample %u caller %04X:%04X\n",
		             static_cast<unsigned>(i), stack_samples[i].words[5],
		             stack_samples[i].words[4]);
		std::fprintf(file, "  ");
		for (const auto byte : caller_bytes[i]) {
			std::fprintf(file, "%02X ", byte);
		}
		std::fprintf(file, "\n");
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_int21_ring.txt", "wt");
	if (!file) {
		return;
	}
	for (size_t i = 0; i < int21_sample_total; ++i) {
		const auto& s = int21_samples[i];
		std::fprintf(file,
		             "sample %u ss=%04X sp=%04X bx=%04X cx=%04X dx=%04X "
		             "top=%04X next=%04X\n",
		             static_cast<unsigned>(i), s.ss, s.sp, s.bx, s.cx, s.dx,
		             mem_readw(PhysicalMake(
		                     s.ss, static_cast<uint16_t>(s.sp))),
		             mem_readw(PhysicalMake(
		                     s.ss, static_cast<uint16_t>(s.sp + 2))));
		for (const auto entry : s.history) {
			if (entry == 0) {
				continue;
			}
			std::fprintf(file, "  %04X:%04X\n",
			             static_cast<uint16_t>(entry >> 16),
			             static_cast<uint16_t>(entry & 0xffff));
		}
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_blitter_args.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file, "entries=%u samples=%u\n",
	             static_cast<unsigned>(blitter_entry_total),
	             static_cast<unsigned>(blitter_sample_total));
	for (size_t i = 0; i < blitter_sample_total; ++i) {
		const auto& s = blitter_samples[i];
		std::fprintf(file,
		             "%04X bp=%04X ax=%04X bx=%04X cx=%04X dx=%04X si=%04X "
		             "di=%04X es=%04X ds=%04X args=",
		             s.ip, s.bp, s.ax, s.bx, s.cx, s.dx, s.si, s.di, s.es,
		             s.ds);
		for (const auto a : s.args) {
			std::fprintf(file, "%04X ", a);
		}
		std::fprintf(file, "\nglyph:");
		for (const auto b : s.glyph) {
			std::fprintf(file, " %02X", b);
		}
		std::fprintf(file, "\n");
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_int16_sites.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file, "total=%u\ncs:ip count last_ah last_ax\n",
	             static_cast<unsigned>(key_site_total));
	{
		std::vector<std::pair<uint32_t, const KeySite*>> sites;
		for (const auto& entry : key_site_table) {
			if (entry.used && entry.count > 0) {
				sites.emplace_back(entry.count, &entry);
			}
		}
		std::sort(sites.begin(), sites.end(),
		          [](const auto& a, const auto& b) { return a.first > b.first; });
		for (const auto& s : sites) {
			std::fprintf(file, "%04X:%04X %u %02X %04X\n", s.second->cs,
			             s.second->ip, s.first, s.second->last_ah,
			             s.second->last_ax);
		}
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_dos_calls.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file, "total=%u\ncs:ip ah count\n",
	             static_cast<unsigned>(dos_call_total));
	{
		std::vector<std::pair<uint32_t, const DosCallSite*>> sites;
		for (const auto& entry : dos_call_table) {
			if (entry.used && entry.count > 0) {
				sites.emplace_back(entry.count, &entry);
			}
		}
		std::sort(sites.begin(), sites.end(),
		          [](const auto& a, const auto& b) { return a.first > b.first; });
		for (const auto& s : sites) {
			std::fprintf(file, "%04X:%04X %02X %u\n", s.second->cs,
			             s.second->ip, s.second->ah, s.first);
		}
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_hot_ip.txt", "wt");
	if (!file) {
		return;
	}
	std::fprintf(file, "samples=%u\ncs:ip count\n",
	             static_cast<unsigned>(hot_site_total));
	{
		std::vector<std::pair<uint32_t, const HotSite*>> sites;
		for (const auto& entry : hot_site_table) {
			if (entry.used && entry.count > 0) {
				sites.emplace_back(entry.count, &entry);
			}
		}
		std::sort(sites.begin(), sites.end(),
		          [](const auto& a, const auto& b) { return a.first > b.first; });
		const size_t limit = std::min<size_t>(sites.size(), 200);
		for (size_t i = 0; i < limit; ++i) {
			std::fprintf(file, "%04X:%04X %u\n", sites[i].second->cs,
			             sites[i].second->ip, sites[i].first);
		}
	}
	std::fclose(file);

	file = sea2_trace_fopen("sea2_entry_stack.txt", "wt");
	if (!file) {
		return;
	}
	for (size_t i = 0; i < entry_sample_total; ++i) {
		const auto& s = entry_samples[i];
		std::fprintf(file, "%04X:%04X ss=%04X sp=%04X stack:", s.cs, s.ip,
		             s.ss, s.sp);
		for (const auto w : s.words) {
			std::fprintf(file, " %04X", w);
		}
		std::fprintf(file, "\n");
	}
	std::fclose(file);
}

uint32_t SEA2_HD_GlyphTraditional(const uint16_t record)
{
	if (record < sea2_glyph_map::FirstRecord) {
		return 0;
	}
	const uint32_t index = record - sea2_glyph_map::FirstRecord;
	if (index >= sea2_glyph_map::RecordCount) {
		return 0;
	}
	return sea2_glyph_map::kEntries[index].traditional;
}

uint32_t SEA2_HD_GlyphSimplified(const uint16_t record)
{
	if (record < sea2_glyph_map::FirstRecord) {
		return 0;
	}
	const uint32_t index = record - sea2_glyph_map::FirstRecord;
	if (index >= sea2_glyph_map::RecordCount) {
		return 0;
	}
	return sea2_glyph_map::kEntries[index].simplified;
}

void SEA2_HD_VerifyGlyphMap()
{
	struct Check {
		uint16_t record;
		uint32_t traditional;
		uint32_t simplified;
	};
	static constexpr Check checks[] = {
	        {684, 0x4E00, 0x4E00},   // 一
	        {1900, 0x5EA6, 0x5EA6},  // 度
	        {2407, 0x6D77, 0x6D77},  // 海
	        {2545, 0x822A, 0x822A},  // 航
	        {3551, 0x9032, 0x8FDB},  // 進 -> 进
	        {5770, 0x7E7C, 0x7EE7},  // 繼 -> 继
	        {5852, 0x7E8C, 0x7EED},  // 續 -> 续
	        {6084, 0x7C72, 0x5401},  // 籲 -> 吁
	};
	uint32_t mapped = 0;
	for (const auto& entry : sea2_glyph_map::kEntries) {
		if (entry.traditional != 0) {
			++mapped;
		}
	}
	bool ok = true;
	for (const auto& check : checks) {
		const auto traditional = SEA2_HD_GlyphTraditional(check.record);
		const auto simplified  = SEA2_HD_GlyphSimplified(check.record);
		if (traditional != check.traditional ||
		    simplified != check.simplified) {
			ok = false;
			LOG_MSG("SEA2HD: glyph map mismatch record=%u got U+%04X/U+%04X expected U+%04X/U+%04X",
			        check.record, static_cast<unsigned>(traditional),
			        static_cast<unsigned>(simplified),
			        static_cast<unsigned>(check.traditional),
			        static_cast<unsigned>(check.simplified));
		}
	}
	LOG_MSG("SEA2HD: glyph map %s; %u/%u records mapped",
	        ok ? "OK" : "BROKEN", static_cast<unsigned>(mapped),
	        static_cast<unsigned>(sea2_glyph_map::RecordCount));
}

// 密码界面自动回车：MAIN.EXE 启动后第一次切到 640x480 16 色（模式 12h）就是
// 密码界面。这里只记下“现在处于密码界面”，真正回车交给 INT 16h 处理函数
// 直接返回，避免按键注入被游戏清空键盘缓冲后丢掉。只生效一次，避免在主菜单
// 里误触。
bool sea2_hd_auto_enter      = true;
bool sea2_hd_auto_enter_sent = false;
bool sea2_hd_password_mode   = false;

void SEA2_HD_SetAutoEnter(const bool enabled)
{
	sea2_hd_auto_enter      = enabled;
	sea2_hd_auto_enter_sent = false;
	sea2_hd_password_mode   = false;
}

void SEA2_HD_NotifyVideoMode(const uint8_t mode)
{
	if (!sea2_hd_auto_enter || sea2_hd_auto_enter_sent) {
		return;
	}
	// 只在 MAIN.EXE 运行期间生效：OPEN.EXE 的开场动画也使用 640x480 16 色，
	// 这里不能把它当成密码界面。
	if (sea2_hd_trace_loadseg == 0) {
		return;
	}
	if (mode == 0x12) {
		sea2_hd_password_mode = true;
	}
}

bool SEA2_HD_TrySkipPasswordKey(uint16_t& key)
{
	if (!sea2_hd_auto_enter || sea2_hd_auto_enter_sent) {
		return false;
	}
	if (sea2_hd_trace_loadseg == 0 || !sea2_hd_password_mode) {
		return false;
	}
	sea2_hd_auto_enter_sent = true;
	key                     = 0x1C0D; // Enter：扫描码 0x1C，ASCII 0x0D
	LOG_MSG("SEA2HD: password screen detected, INT16 returns Enter");
	return true;
}

void SEA2_HD_SetMode(const std::string& mode, const std::string& assets_path)
{
	const auto new_hd_enabled = iequals(mode, "on");
	if (hd_enabled != new_hd_enabled) {
		draw_commands.clear();
		frame_dirty = true;
	}
	hd_enabled = new_hd_enabled;
	// 只在 HD 开启时跟踪显存写入；关闭时页处理器里只剩一次布尔判断。
	sea2_hd_vga_write_trace = hd_enabled;
	if (!hd_enabled) {
		window_rect_count = 0;
		window_order      = 0;
		keep_mask_count   = 0;
		frame_base_batch  = 0;
		frame_base_known  = false;
		window_occludes_valid = false;
		for (auto& candidate : window_candidates) {
			candidate = {};
		}
		vga_write_planes.fill(0);
		vga_write_dirty = false;
		vga_write_accum.fill(0);
		vga_write_accum_batches = 0;
		vga_write_accum_still   = 0;
		pointer_trail_head  = 0;
		pointer_trail_count = 0;
	}
	trace_enabled = iequals(mode, "trace");
	sea2_hd_string_trace = trace_enabled;
	// trace 模式也要跟踪显存写入，内景画探针靠它定位写入点。
	if (trace_enabled) {
		sea2_hd_vga_write_trace = true;
	}

	const std::filesystem::path new_root =
	        assets_path.empty() ? "../assets/hd" : assets_path;
	const std::filesystem::path new_original_root =
	        new_root.parent_path() / "original";
	if (assets_root != new_root || assets_original_root != new_original_root) {
		assets_root          = new_root;
		assets_original_root = new_original_root;
		reset_assets();
		frame_dirty = true;
	}

	if (!hd_enabled && !trace_enabled) {
		SEA2_HD_ClearProgram();
	}
}

bool SEA2_HD_IsActive()
{
	return hd_enabled && sea2_hd_trace_loadseg != 0;
}

bool SEA2_HD_NeedsFrame()
{
	if (!hd_enabled) {
		return false;
	}
	if (frame_dirty) {
		return true;
	}
	// A box that is still settling needs the next frame to be composited even
	// when the game itself draws nothing, otherwise it could stay unlocked (and
	// therefore low resolution) as long as the screen does not change.
	for (const auto& command : draw_commands) {
		if (!command.locked && command.unsettled < KaoSettleGiveUpFrames) {
			return true;
		}
	}
	// 候选矩形要"年龄"到 WindowCandidateAge 才登记为窗口，而年龄只在合成
	// 时增长。画面画完就不再变化（静态菜单）时，没有这一条就永远凑不满，
	// 菜单既登记不上、也无从核对。
	for (const auto& candidate : window_candidates) {
		if (candidate.used) {
			return true;
		}
	}
	return false;
}

// 静态帧节流：源帧与上一帧完全一致时，合成结果只可能因为内部状态（立绘
// 锁存、窗口候选年龄、自举计数）随时间推进而改变，而像素本身没有变化。
// 这类帧整帧重算（并整帧上传 16MB 纹理）是港口 / 建筑等静态画面卡顿的主因。
// 这里每隔 StaticFrameInterval 帧放行一帧，其余直接跳过合成与上传；状态机
// 最多延后几帧推进，画面没有任何变化。
bool SEA2_HD_WantsFrame(const uint32_t* source, const int source_width,
                        const int source_height)
{
	if (!hd_enabled || !source || source_width != VgaWidth ||
	    source_height != VgaHeight) {
		return true;
	}
	if (frame_dirty) {
		return true;
	}
	static std::vector<uint32_t> last_source;
	static int skip_count = 0;

	const auto count = static_cast<size_t>(source_width) * source_height;
	const bool same = last_source.size() == count &&
	                  std::memcmp(last_source.data(), source,
	                              count * sizeof(uint32_t)) == 0;
	if (!same) {
		last_source.assign(source, source + count);
		skip_count = 0;
		return true;
	}
	if (skip_count > 0) {
		--skip_count;
		return false;
	}
	skip_count = StaticFrameInterval - 1;
	return true;
}

void SEA2_HD_AdvanceFrame()
{
	blit_seq_flush_frame();
	if (sea2_hd_string_trace) {
		scene_frame_flush(blit_seq_frames);
	}
	++blit_seq_frames;
	if (sea2_hd_string_trace) {
		if (++string_op_frames >= StringOpDumpInterval) {
			string_op_frames = 0;
			SEA2_HD_DumpStringTrace();
		}
	}
}

void SEA2_HD_SetSceneGate(const bool enabled)
{
	sea2_scene_gate_enabled = enabled;
	if (!enabled) {
		// 关掉门控时把场景状态清空，下次打开从头识别。
		sea2_scene          = Sea2Scene::Unknown;
		scene_probe_pending = false;
	}
}

// ---------------------------------------------------------------
// 面板数字扫描
//
// 游戏换场景时常常先把整块面板一次性恢复出来（包含数字），之后才逐个字符
// blit 重绘。整块恢复没有逐字符的 blit，登记钩子什么也看不到，于是面板上的
// 数字要等到第二次重绘才会被替换。这里直接在左右两条面板列上按 8x16 网格
// 认字形：整格只有两种颜色、且其中一种正好构成一张 8x16 的数字位图，就登记
// 成数字格，后面的识别和替换逻辑照旧。
// ---------------------------------------------------------------

struct PanelRegion {
	int x0;
	int x1;
};

constexpr PanelRegion PanelScanRegions[] = {{0, 240}, {480, 640}};

// 面板区域变了没有：变了才值得再扫一次。
uint64_t hash_panel_region(const uint32_t* source, const int source_width)
{
	uint64_t hash = 1469598103934665603ull;
	for (const auto& region : PanelScanRegions) {
		for (int y = 0; y + AsciiGlyphHeight <= VgaHeight - ContentYOffset;
		     y += 8) {
			const auto* line =
			        source +
			        static_cast<size_t>(y + ContentYOffset) * source_width;
			for (int x = region.x0; x < region.x1; x += 8) {
				hash = (hash ^ line[x]) * 1099511628211ull;
			}
		}
	}
	return hash;
}

#pragma endregion

// ============================================================================
// 模块 5 · 港口面板与港口地图
// 港口面板数字扫描、地图模板定位、调色板测量、地图绘制与载入。
// ============================================================================
#pragma region Module 5 - Port panel and port map
int scan_panel_digits(const uint32_t* source, const int source_width)
{
	if (source_width != VgaWidth) {
		return 0;
	}
	int found = 0;
	for (const auto& region : PanelScanRegions) {
		for (int y = 0; y + AsciiGlyphHeight <= VgaHeight - ContentYOffset;
		     y += 8) {
			for (int x = region.x0; x + AsciiGlyphWidth <= region.x1; x += 8) {
				const auto* top =
				        source +
				        static_cast<size_t>(y + ContentYOffset) * source_width +
				        x;
				// 整格必须只有两种颜色：多一种就说明是画、是对话框、
				// 是抖动底，一律不认。
				uint32_t colours[2] = {};
				int counts[2]       = {};
				int used            = 0;
				bool too_many       = false;
				for (int row = 0; row < AsciiGlyphHeight && !too_many; ++row) {
					const auto* line = top + static_cast<size_t>(row) * source_width;
					for (int col = 0; col < AsciiGlyphWidth; ++col) {
						const auto colour = line[col];
						int i = 0;
						for (; i < used; ++i) {
							if (colours[i] == colour) {
								break;
							}
						}
						if (i == used) {
							if (used == 2) {
								too_many = true;
								break;
							}
							colours[used] = colour;
							counts[used]  = 0;
							++used;
						}
						++counts[i];
					}
				}
				if (too_many || used != 2 || counts[0] == 0 || counts[1] == 0) {
					continue;
				}
				// 两种颜色里必有一种是笔画：两种都试，能对上一张数字位图
				// 才算数。
				for (int ink_index = 0; ink_index < 2; ++ink_index) {
					const auto ink_colour = colours[ink_index];
					// 面板配色学到之后，笔画色必须是面板墨色。两种颜色各试
					// 一次的话，"把纸色当笔画"也能对上一张反色字形，登记出来
					// 的格子 ink 就成了纸色——正好和对话框纸色相同，遮挡判定
					// 对它完全失效。配色还没学到时不能拦，否则整块恢复、没有
					// 逐字符 blit 的面板就永远没人扫；那种情况交给绘制前"必须
					// 看得见自己的墨色"兜住。
					if (ascii_panel_valid && ascii_panel_ink != ascii_panel_bg &&
					    !colour_close(ink_colour, ascii_panel_ink)) {
						continue;
					}
					uint8_t bitmap[AsciiGlyphBytes] = {};
					for (int row = 0; row < AsciiGlyphHeight; ++row) {
						const auto* line =
						        top + static_cast<size_t>(row) * source_width;
						uint8_t bits = 0;
						for (int col = 0; col < AsciiGlyphWidth; ++col) {
							if (line[col] == ink_colour) {
								bits = static_cast<uint8_t>(bits | (0x80u >> col));
							}
						}
						bitmap[row] = bits;
					}
					const int code = ascii_from_bitmap(bitmap);
					if (code < '0' || code > '9') {
						continue;
					}
					register_ascii_cell(static_cast<uint16_t>(x),
					                    static_cast<uint16_t>(y),
					                    static_cast<uint8_t>(code));
					++found;
					break;
				}
			}
		}
	}
	return found;
}

// The port is drawn with a 16 colour palette that the game swaps as the day
// passes. Those colours come out of the VGA's six bit per channel DAC, so the two
// low bits are rounding only and are dropped here: a colour of the reference map
// and the same colour in the frame then compare equal whichever time of day
// produced them.
uint32_t port_colour(const uint32_t rgb)
{
	return (((rgb >> 18) & 0x3f) << 12) | (((rgb >> 10) & 0x3f) << 6) |
	       ((rgb >> 2) & 0x3f);
}

// One hash per 16x16 cell. Both the map and the window are grid aligned, so a
// cell either is exactly that tile or it is not, and a window full of them pins
// the offset to the tile without any tolerance to tune.
uint64_t hash_port_cell(const uint32_t* pixels, const int stride)
{
	uint64_t hash = 0xcbf29ce484222325ull;
	for (int y = 0; y < PortMapStep; ++y) {
		const auto* row = pixels + static_cast<size_t>(y) * stride;
		for (int x = 0; x < PortMapStep; ++x) {
			hash = (hash ^ port_colour(row[x])) * 0x100000001b3ull;
		}
	}
	return hash;
}

void hash_port_window(const uint32_t* source, const int source_width,
                      std::array<uint64_t, PortMapCellCount>& window)
{
	for (int ty = 0; ty < PortMapCells; ++ty) {
		for (int tx = 0; tx < PortMapCells; ++tx) {
			window[ty * PortMapCells + tx] = hash_port_cell(
			        source +
			                static_cast<size_t>(PortMapWindowY + ty * PortMapStep) *
			                        source_width +
			                PortMapWindowX + tx * PortMapStep,
			        source_width);
		}
	}
}

// The same cell, described by which of its neighbouring pixels are the same
// colour instead of by the colours themselves. A palette is a function of the
// colour index, so a fade can only turn a pair of different pixels into an equal
// one: every bit that is set here stays set while the screen fades in, which is
// what makes the cell recognisable before its palette has arrived.
void port_cell_relations(const uint32_t* pixels, const int stride,
                         std::array<uint64_t, PortMapRelationWords>& relations)
{
	relations.fill(0);
	const auto set_equal = [&relations](const int bit, const uint32_t a,
	                                    const uint32_t b) {
		if ((a & 0x00ffffffu) == (b & 0x00ffffffu)) {
			relations[static_cast<size_t>(bit) / 64] |= 1ull << (bit % 64);
		}
	};
	for (int y = 0; y < PortMapStep; ++y) {
		const auto* row = pixels + static_cast<size_t>(y) * stride;
		for (int x = 0; x < PortMapStep - 1; ++x) {
			set_equal(y * (PortMapStep - 1) + x, row[x], row[x + 1]);
		}
	}
	for (int y = 0; y < PortMapStep - 1; ++y) {
		const auto* row   = pixels + static_cast<size_t>(y) * stride;
		const auto* below = row + stride;
		for (int x = 0; x < PortMapStep; ++x) {
			set_equal(PortMapRightBits + y * PortMapStep + x, row[x], below[x]);
		}
	}
}

uint64_t hash_port_relations(
        const std::array<uint64_t, PortMapRelationWords>& relations)
{
	uint64_t hash = 0xcbf29ce484222325ull;
	for (const auto word : relations) {
		hash = (hash ^ word) * 0x100000001b3ull;
	}
	return hash;
}

void hash_port_window_relations(const uint32_t* source, const int source_width,
                                std::array<uint64_t, PortMapCellCount>& window)
{
	std::array<uint64_t, PortMapRelationWords> relations = {};
	for (int ty = 0; ty < PortMapCells; ++ty) {
		for (int tx = 0; tx < PortMapCells; ++tx) {
			port_cell_relations(
			        source +
			                static_cast<size_t>(PortMapWindowY + ty * PortMapStep) *
			                        source_width +
			                PortMapWindowX + tx * PortMapStep,
			        source_width, relations);
			window[ty * PortMapCells + tx] = hash_port_relations(relations);
		}
	}
}

// How many cells of the window show the very tile the map has at that offset.
int score_port_offset(
        const std::array<uint64_t, PortMapGridSize * PortMapGridSize>& cells,
        const int step_x, const int step_y,
        const std::array<uint64_t, PortMapCellCount>& window)
{
	int same = 0;
	for (int ty = 0; ty < PortMapCells; ++ty) {
		const auto* row = cells.data() +
		                  static_cast<size_t>(step_y + ty) * PortMapGridSize +
		                  step_x;
		for (int tx = 0; tx < PortMapCells; ++tx) {
			same += row[tx] == window[ty * PortMapCells + tx] ? 1 : 0;
		}
	}
	return same;
}

// The same score, but the cells the game painted a panel over are left out: a
// message box can hide more than half of the port, and the part that is still
// the map has to decide on its own. Panels cover a large flat area, so they are
// found without knowing where the game put the box - see port_panel_mask().
int score_port_offset_with_panels(
        const std::array<uint64_t, PortMapGridSize * PortMapGridSize>& cells,
        const int step_x, const int step_y,
        const std::array<uint64_t, PortMapCellCount>& window,
        const uint8_t* panel, int& panels_out)
{
	int same   = 0;
	int panels = 0;
	for (int ty = 0; ty < PortMapCells; ++ty) {
		const auto* row = cells.data() +
		                  static_cast<size_t>(step_y + ty) * PortMapGridSize +
		                  step_x;
		for (int tx = 0; tx < PortMapCells; ++tx) {
			int paper = 0;
			for (int y = 0; y < PortMapStep; ++y) {
				const auto* line = panel +
				                   static_cast<size_t>(ty * PortMapStep + y) *
				                           PortMapWindowSize +
				                   tx * PortMapStep;
				for (int x = 0; x < PortMapStep; ++x) {
					paper += (line[x] & 3) == 3 ? 1 : 0;
				}
			}
			if (paper >= PortMapPanelCellPixels) {
				++panels;
				continue;
			}
			same += row[tx] == window[ty * PortMapCells + tx] ? 1 : 0;
		}
	}
	panels_out = panels;
	return same;
}

// The cell whose picture repeats in the fewest places pins the offset; every
// place that picture appears is tried and the whole window decides.
bool locate_port_map(
        const std::array<uint64_t, PortMapGridSize * PortMapGridSize>& cells,
        const std::unordered_map<uint64_t, std::vector<uint16_t>>& index,
        const int min_cells,
        const std::array<uint64_t, PortMapCellCount>& window,
        const int keep_step_x, const int keep_step_y, int& step_x, int& step_y,
        int& best_score_out, int& known_out)
{
	auto anchor         = -1;
	auto anchor_repeats = PortMapAnchorMax + 1;
	known_out           = 0;
	for (int i = 0; i < PortMapCellCount; ++i) {
		const auto it = index.find(window[static_cast<size_t>(i)]);
		if (it == index.end()) {
			continue;
		}
		++known_out;
		if (it->second.size() < anchor_repeats) {
			anchor         = i;
			anchor_repeats = it->second.size();
			if (anchor_repeats == 1) {
				break;
			}
		}
	}
	if (anchor < 0) {
		best_score_out = -1;
		return false;
	}

	const auto anchor_step_x = anchor % PortMapCells;
	const auto anchor_step_y = anchor / PortMapCells;
	int best_score           = -1;
	int best_x               = 0;
	int best_y               = 0;
	const auto& places =
	        index.find(window[static_cast<size_t>(anchor)])->second;
	for (const auto cell : places) {
		const auto x = static_cast<int>(cell) % PortMapGridSize - anchor_step_x;
		const auto y = static_cast<int>(cell) / PortMapGridSize - anchor_step_y;
		if (x < 0 || y < 0 || x > PortMapOffsetSteps || y > PortMapOffsetSteps) {
			continue;
		}
		const auto score = score_port_offset(cells, x, y, window);
		const auto keeps = x == keep_step_x && y == keep_step_y;
		// A picture that repeats leaves several offsets equally good; staying
		// where it was keeps the artwork from jumping between them.
		if (score > best_score || (score == best_score && keeps)) {
			best_score = score;
			best_x     = x;
			best_y     = y;
		}
	}
	best_score_out = best_score;
	if (best_score < min_cells) {
		return false;
	}
	step_x = best_x;
	step_y = best_y;
	return true;
}

// How much of the window is black, sampled. A screen the game is still painting
// is mostly black, one that is simply something else is not.
int dark_pixels(const uint32_t* source, const int source_width)
{
	int dark = 0;
	for (int y = 0; y < PortMapWindowSize; y += 8) {
		const auto* row = source +
		                  static_cast<size_t>(PortMapWindowY + y) * source_width +
		                  PortMapWindowX;
		for (int x = 0; x < PortMapWindowSize; x += 8) {
			const auto colour = row[x];
			dark += ((colour >> 16) & 0xff) + ((colour >> 8) & 0xff) +
			                (colour & 0xff) <
			        30;
		}
	}
	return dark;
}

// Marks the pixels of the window the game painted a panel over. Only a pixel
// that sits in a long flat run across *and* down is paper: every one of the
// map's tiles is dithered, so the map never has such an area, while a message
// box, a label or a menu is one colour over a large area.
void port_panel_mask(const uint32_t* source, const int source_width,
                     uint8_t* panel)
{
	std::memset(panel, 0,
	            static_cast<size_t>(PortMapWindowSize) * PortMapWindowSize);
	for (int y = 0; y < PortMapWindowSize; ++y) {
		const auto* row = source +
		                  static_cast<size_t>(PortMapWindowY + y) * source_width +
		                  PortMapWindowX;
		for (int x = 0; x < PortMapWindowSize;) {
			const auto colour = row[x] & 0x00ffffffu;
			auto end          = x + 1;
			while (end < PortMapWindowSize &&
			       (row[end] & 0x00ffffffu) == colour) {
				++end;
			}
			if (end - x >= PortMapPanelRun) {
				for (auto i = x; i < end; ++i) {
					panel[static_cast<size_t>(y) * PortMapWindowSize + i] |= 1;
				}
			}
			x = end;
		}
	}
	for (int x = 0; x < PortMapWindowSize; ++x) {
		const auto column = static_cast<size_t>(PortMapWindowX + x);
		for (int y = 0; y < PortMapWindowSize;) {
			const auto colour =
			        source[static_cast<size_t>(PortMapWindowY + y) * source_width +
			               column] &
			        0x00ffffffu;
			auto end = y + 1;
			while (end < PortMapWindowSize &&
			       (source[static_cast<size_t>(PortMapWindowY + end) *
			                       source_width +
			               column] &
			        0x00ffffffu) == colour) {
				++end;
			}
			if (end - y >= PortMapPanelRun) {
				for (auto i = y; i < end; ++i) {
					panel[static_cast<size_t>(i) * PortMapWindowSize + x] |= 2;
				}
			}
			y = end;
		}
	}
}

// The game fades its screen out whenever it leaves the map, so for a few frames
// the window is a darker copy of it rather than an exact one. Such a window is
// still the map, and the fade is a darkening of the palette - often with every
// other pixel already black - so the pixels that are black carry no information
// about the scale and are left out. One brightness per channel is fitted on the
// rest.
bool port_map_fit_gain(const PortMap& map, const int step_x, const int step_y,
                       const uint32_t* source, const int source_width,
                       std::array<float, 3>& scale)
{
	const auto lit = [](const uint32_t colour) {
		return ((colour >> 16) & 0xff) + ((colour >> 8) & 0xff) +
		               (colour & 0xff) >=
		       30;
	};

	double source_sum[3]   = {0.0, 0.0, 0.0};
	double expected_sum[3] = {0.0, 0.0, 0.0};
	int fitted             = 0;
	for (int y = 0; y < PortMapWindowSize; y += 4) {
		const auto* row = source +
		                  static_cast<size_t>(PortMapWindowY + y) * source_width +
		                  PortMapWindowX;
		const auto* expected = map.pixels.data() +
		                       static_cast<size_t>(step_y * PortMapStep + y) *
		                               PortMapSize +
		                       step_x * PortMapStep;
		for (int x = 0; x < PortMapWindowSize; x += 4) {
			const auto actual = row[x];
			const auto want   = expected[x];
			if (!lit(actual) || !lit(want)) {
				continue;
			}
			source_sum[0] += (actual >> 16) & 0xff;
			source_sum[1] += (actual >> 8) & 0xff;
			source_sum[2] += actual & 0xff;
			expected_sum[0] += (want >> 16) & 0xff;
			expected_sum[1] += (want >> 8) & 0xff;
			expected_sum[2] += want & 0xff;
			++fitted;
		}
	}
	if (fitted < 60) {
		return false;
	}

	for (auto i = 0; i < 3; ++i) {
		const auto channel = static_cast<size_t>(i);
		if (expected_sum[channel] < 1.0) {
			return false;
		}
		const auto ratio = static_cast<float>(source_sum[channel] /
		                                      expected_sum[channel]);
		if (ratio < 0.10f || ratio > 4.0f) {
			return false;
		}
		scale[channel] = ratio;
	}
	return true;
}

// The game paints the whole port with one palette, so each of the handful of
// colours the map is made of turns into exactly one colour on screen. Which one
// is read off the window itself: within the cells whose equality pattern is the
// map's - they cannot hold the character or a dialog - the screen colour that
// owns a map colour is the one the palette produced from it. That mapping is
// exact whatever the palette is, so no fade and no time of day between the
// stored ones has to be guessed at.
//
// One stored colour can be sent to two screen colours: the four times of day
// were read off screenshots, and two entries of the game's palette that looked
// alike there are told apart again by a palette that fades in between. The map
// dithers those two entries in an even pattern, so whenever the split is even
// both halves are adopted; a dialog or the character instead leaves one large
// and one small part, and such a colour is still refused.
//
// The cells are only consulted when the window's pattern is the map's. A
// trusted offset - the frame before drew the port at it - relaxes how much of
// the window the mapping has to explain, because a palette that fades to black
// makes neighbouring colours equal and breaks the pattern while the port is
// still there. The cells are checked in every case: reading the palette off the
// whole window would draw the character and the dialogs into it and step the
// brightness of the port for the frames the bridge is in use.
bool measure_port_palette(const PortMap& map, const int step_x, const int step_y,
                          const std::array<uint64_t, PortMapCellCount>& window,
                          const uint32_t* source, const int source_width,
                          std::vector<std::pair<uint32_t, uint32_t>>& pairs,
                          const bool bridge = false)
{
	const auto previous = pairs;
	std::unordered_map<uint32_t, std::unordered_map<uint32_t, int>> seen = {};
	const auto sample_step                                               = 4;
	const auto* panel = port_map_panel_ready ? port_map_panel.data() : nullptr;
	for (int ty = 0; ty < PortMapCells; ++ty) {
		for (int tx = 0; tx < PortMapCells; ++tx) {
			const auto cell = (step_y + ty) * PortMapGridSize + step_x + tx;
			if (window[ty * PortMapCells + tx] !=
			    map.relation_hashes[static_cast<size_t>(cell)]) {
				continue;
			}
			const auto source_x = PortMapWindowX + tx * PortMapStep;
			const auto source_y = PortMapWindowY + ty * PortMapStep;
			const auto* map_x0 =
			        map.pixels.data() +
			        static_cast<size_t>(step_y * PortMapStep + ty * PortMapStep) *
			                        PortMapSize +
			        (step_x + tx) * PortMapStep;
			for (int y = 0; y < PortMapStep; y += sample_step) {
				const auto* row = source +
				                  static_cast<size_t>(source_y + y) *
				                          source_width +
				                  source_x;
				const auto* expected =
				        map_x0 + static_cast<size_t>(y) * PortMapSize;
				const auto* mask = panel == nullptr
				                           ? nullptr
				                           : panel +
				                                     static_cast<size_t>(
				                                             ty * PortMapStep + y) *
				                                             PortMapWindowSize +
				                                     tx * PortMapStep;
				for (int x = 0; x < PortMapStep; x += sample_step) {
					if (mask != nullptr && (mask[x] & 3) == 3) {
						continue;
					}
					++seen[expected[x] & 0x00ffffffu][row[x] & 0x00ffffffu];
				}
			}
		}
	}

	// The mapping is only replaced by a frame that really produced one. A single
	// unreadable frame would otherwise drop the drawing back onto the other path
	// and the port would change its brightness for that frame, which is exactly
	// what flickers while the character walks.
	std::vector<std::pair<uint32_t, uint32_t>> measured = {};
	for (const auto& [colour, screens] : seen) {
		auto total       = 0;
		auto best        = 0;
		auto best_colour = 0u;
		auto next        = 0;
		auto next_colour = 0u;
		for (const auto& [screen, count] : screens) {
			total += count;
			if (count > best) {
				next        = best;
				next_colour = best_colour;
				best        = count;
				best_colour = screen;
			} else if (count > next) {
				next        = count;
				next_colour = screen;
			}
		}
		// A colour mostly given to something else is not the palette's doing.
		if (best * 4 >= total * 3) {
			measured.emplace_back(colour, best_colour);
			continue;
		}
		// Two entries of the map's palette that share this colour in the stored
		// picture, told apart again by the palette of this frame.
		if (next * 100 >= total * 30 && (best + next) * 100 >= total * 90) {
			measured.emplace_back(colour, best_colour);
			measured.emplace_back(colour, next_colour);
		}
	}
	if (bridge) {
		// The cells were checked against the map's pattern before they were
		// read, so the mapping they gave explains itself. Only a screen that
		// has gone black is refused: it holds a single colour, and drawing
		// there would invent detail the game does not show.
		auto distinct = std::vector<uint32_t>{};
		for (const auto& [colour, screen] : measured) {
			static_cast<void>(colour);
			if (std::find(distinct.begin(), distinct.end(), screen) ==
			    distinct.end()) {
				distinct.push_back(screen);
			}
		}
		if (distinct.size() < PortMapBridgeMinColours) {
			return false;
		}
	}
	// A colour this frame had no trusted sample for keeps the mapping of the
	// frame before. The palette moves gradually, and leaving the colour out
	// would draw that part of the port at the game's resolution instead.
	for (const auto& [colour, screen] : previous) {
		const auto known = std::any_of(measured.begin(), measured.end(),
		                               [colour](const auto& pair) {
			                               return pair.first == colour;
		                               });
		if (!known) {
			measured.emplace_back(colour, screen);
		}
	}
	if (measured.empty()) {
		return false;
	}
	std::sort(measured.begin(), measured.end());
	pairs = std::move(measured);
	return true;
}

// The fitted brightness is only trusted when almost every pixel agrees with it.
bool port_map_scaled(const PortMap& map, const int step_x, const int step_y,
                     const uint32_t* source, const int source_width,
                     std::array<float, 3>& scale)
{
	const auto lit = [](const uint32_t colour) {
		return ((colour >> 16) & 0xff) + ((colour >> 8) & 0xff) +
		               (colour & 0xff) >=
		       30;
	};

	if (!port_map_fit_gain(map, step_x, step_y, source, source_width, scale)) {
		return false;
	}

	int agree  = 0;
	int looked = 0;
	for (int y = 0; y < PortMapWindowSize; y += 4) {
		const auto* row = source +
		                  static_cast<size_t>(PortMapWindowY + y) * source_width +
		                  PortMapWindowX;
		const auto* expected = map.pixels.data() +
		                       static_cast<size_t>(step_y * PortMapStep + y) *
		                               PortMapSize +
		                       step_x * PortMapStep;
		for (int x = 0; x < PortMapWindowSize; x += 4) {
			const auto actual = row[x];
			const auto want   = expected[x];
			if (!lit(actual) || !lit(want)) {
				continue;
			}
			const auto dr = static_cast<int>((actual >> 16) & 0xff) -
			                std::min(255,
			                         static_cast<int>(((want >> 16) & 0xff) *
			                                          scale[0]));
			const auto dg = static_cast<int>((actual >> 8) & 0xff) -
			                std::min(255,
			                         static_cast<int>(((want >> 8) & 0xff) *
			                                          scale[1]));
			const auto db = static_cast<int>(actual & 0xff) -
			                std::min(255,
			                         static_cast<int>((want & 0xff) * scale[2]));
			++looked;
			if (dr >= -14 && dr <= 14 && dg >= -14 && dg <= 14 && db >= -14 &&
			    db <= 14) {
				++agree;
			}
		}
	}
	return looked >= 60 && agree * 100 >= looked * 90;
}

// One step of walking moves the window by exactly one cell. A 24x24 window is
// 576 cells, so a single cell that moved still scores 552 - above the keep
// threshold - and holding that offset would draw the artwork one cell off,
// leaving most pixels unverified and the port looking like it fell back to the
// game's own picture. The four neighbours are scored as well and the best one is
// taken when it is clearly better.
void refine_port_offset(
        const std::array<uint64_t, PortMapGridSize * PortMapGridSize>& cells,
        const std::array<uint64_t, PortMapCellCount>& window,
        int& step_x, int& step_y, int& score)
{
	auto best_x    = step_x;
	auto best_y    = step_y;
	auto best      = score;
	const auto try_offsets = {std::pair<int, int>{-1, 0}, {1, 0}, {0, -1},
	                          {0, 1}};
	for (const auto& [dx, dy] : try_offsets) {
		const int x = step_x + dx;
		const int y = step_y + dy;
		if (x < 0 || y < 0 || x + PortMapCells > PortMapGridSize ||
		    y + PortMapCells > PortMapGridSize) {
			continue;
		}
		const auto neighbour = score_port_offset(cells, x, y, window);
		if (neighbour > best) {
			best   = neighbour;
			best_x = x;
			best_y = y;
		}
	}
	if (best_x == step_x && best_y == step_y) {
		return;
	}
	if (best < score + 4) {
		return;
	}
	step_x            = best_x;
	step_y            = best_y;
	score             = best;
	port_map_offset_x = step_x * PortMapStep;
	port_map_offset_y = step_y * PortMapStep;
}

// Decides for this frame whether the window shows a map, and where. The map and
// its offset are remembered while something else is on screen (a building, a
// shop, a dialog), so walking back out needs no search at all.
void update_port_map(const uint32_t* source, const int source_width)
{
	if (port_maps.empty()) {
		return;
	}

	std::array<uint64_t, PortMapCellCount> window = {};
	hash_port_window(source, source_width, window);

	const auto selected = port_map_selected;
	int keep_x          = port_map_offset_x / PortMapStep;
	int keep_y          = port_map_offset_y / PortMapStep;

	port_map_visible  = false;
	port_map_fade     = {1.0f, 1.0f, 1.0f};
	port_map_measured = false;
	port_map_panel_ready = false;
	std::array<uint64_t, PortMapCellCount> relation_window = {};
	bool relation_window_ready                              = false;
	const auto relation_window_of =
	        [&]() -> const std::array<uint64_t, PortMapCellCount>& {
		if (!relation_window_ready) {
			hash_port_window_relations(source, source_width, relation_window);
			relation_window_ready = true;
		}
		return relation_window;
	};
	int keep_score      = -1;
	int relation_keep   = -1;
	bool scaled_ok      = false;
	std::array<float, 3> scale = {};
	if (selected >= 0) {
		const auto& map = port_maps[static_cast<size_t>(selected)];
		keep_score      = score_port_offset(map.cells, keep_x, keep_y, window);
		refine_port_offset(map.cells, window, keep_x, keep_y, keep_score);
		if (keep_score >= PortMapKeepCells) {
			// The window is the map and its palette is the stored one, but the
			// same drawing is used here as for every other palette: the artwork
			// keeps the colour the game shows and only adds its own detail, so
			// the port neither brightens nor changes its look between frames.
			port_map_visible  = true;
			port_map_measured = measure_port_palette(
			                           map, keep_x, keep_y,
			                           relation_window_of(), source, source_width,
			                           port_map_palette_pairs) ||
			                    !port_map_palette_pairs.empty();
			return;
		}

		// A fade out keeps the very same map on screen, only darker, so the
		// artwork is dimmed with it instead of handing the window back to the
		// game's own pixels until the fade is over.
		scaled_ok = port_map_scaled(map, keep_x, keep_y, source, source_width,
		                            scale);

		if (scaled_ok) {
			// A fade is a palette that got darker entry by entry, so the same
			// measurement describes it exactly; the fitted brightness is only
			// the fallback for a frame it cannot describe.
			port_map_visible  = true;
			port_map_fade     = scale;
			port_map_measured = measure_port_palette(
			                           map, keep_x, keep_y,
			                           relation_window_of(), source, source_width,
			                           port_map_palette_pairs) ||
			                    !port_map_palette_pairs.empty();
			return;
		}

		// The palette is neither the stored one nor a darkening of it: the game
		// fades its palette in entry by entry, and between the stored times of day
		// it blends them. The picture is complete all the same, so the window is
		// checked once more by the equality pattern of its cells, which such a
		// palette cannot change.
		const auto relation_keep_score = score_port_offset(
		        map.relation_hashes, keep_x, keep_y, relation_window_of());
		relation_keep = relation_keep_score;
		refine_port_offset(map.relation_hashes, relation_window_of(), keep_x,
		                   keep_y, relation_keep);
		if (relation_keep >= PortMapKeepCells) {
			port_map_visible  = true;
			port_map_measured = measure_port_palette(
			                           map, keep_x, keep_y,
			                           relation_window_of(), source, source_width,
			                           port_map_palette_pairs) ||
			                    !port_map_palette_pairs.empty();
			return;
		}

		// A message box the game opens over the port covers a large flat area,
		// and then neither the colours nor the equality pattern of the whole
		// window describe the map any more, even though the port has not moved.
		// The paper is recognised and left out, and the part of the window that
		// is still the map decides on its own - with the very colours of this
		// frame, so nothing is drawn brighter or darker than the game shows it.
		port_panel_mask(source, source_width, port_map_panel.data());
		port_map_panel_ready = true;
		int panels = 0;
		auto visible_cells = score_port_offset_with_panels(
		        map.cells, keep_x, keep_y, window, port_map_panel.data(),
		        panels);
		auto panels_by_relations = false;
		if (panels >= PortMapPanelMinCells && panels <= PortMapPanelMaxCells) {
			const auto rest  = PortMapCellCount - panels;
			const auto needs = (rest * PortMapPanelKeepPercent) / 100;
			if (visible_cells < needs) {
				visible_cells = score_port_offset_with_panels(
				        map.relation_hashes, keep_x, keep_y,
				        relation_window_of(), port_map_panel.data(), panels);
				panels_by_relations = true;
			}
			// Drawing a frame that a box partly covers is only safe with the
			// colours read off this very frame: the mapping of the frame before
			// can be brighter than the screen and would show as a flash.
			if (visible_cells >= needs &&
			    measure_port_palette(map, keep_x, keep_y, relation_window_of(),
			                         source, source_width,
			                         port_map_palette_pairs)) {
				port_map_visible  = true;
				port_map_measured = true;
				return;
			}
		}
		// The game fades its whole palette out on its way into a building, and on
		// the way to black the entries collapse: colours the stored map keeps
		// apart become one, the equality pattern of the cells changes and the
		// port is no longer recognised although it is plainly still on screen.
		// It cannot move while the palette fades, so the offset of the frame
		// before is kept and the palette is read off the whole window - a screen
		// that already went all the way to black is refused by that measurement
		// itself, because it holds a single colour and no detail of the port can
		// be told apart in it. A building or a shop does not share the pattern at
		// all and is still left alone.
		if (port_map_drew_last && relation_keep >= PortMapBridgeMinCells &&
		    measure_port_palette(map, keep_x, keep_y, relation_window_of(),
		                         source, source_width, port_map_palette_pairs,
		                         true)) {
			port_map_visible  = true;
			port_map_measured = true;
			return;
		}
	}

	if (port_map_retry > 0) {
		--port_map_retry;
		return;
	}

	int best_any  = -1;
	int known_any = 0;
	for (auto i = 0; i < static_cast<int>(port_maps.size()); ++i) {
		const auto& map   = port_maps[static_cast<size_t>(i)];
		const auto repeat = i == selected;
		int step_x        = 0;
		int step_y        = 0;
		int best          = -1;
		int known         = 0;
		auto found        = locate_port_map(
		        map.cells, map.cell_index, PortMapMinCells, window,
		        repeat ? keep_x : -1, repeat ? keep_y : -1, step_x, step_y, best,
		        known);

		// The colours of a window that is still fading in match nothing, but the
		// equality pattern of its cells already is the map's, so the same search is
		// run once more on that pattern before the frame is given up on.
		auto relations = false;
		if (!found) {
			found = locate_port_map(
			        map.relation_hashes, map.relation_index,
			        PortMapRelationMinCells, relation_window_of(),
			        repeat ? keep_x : -1, repeat ? keep_y : -1, step_x, step_y,
			        best, known);
			relations = found;
		}
		if (!found) {
			if (best > best_any) {
				best_any  = best;
				known_any = known;
			}
			continue;
		}
		if (port_map_selected != i) {
			// Another port: a mapping read off the previous one says nothing
			// about the colours of this one.
			port_map_palette_pairs.clear();
		}
		port_map_selected  = i;
		port_map_offset_x  = step_x * PortMapStep;
		port_map_offset_y  = step_y * PortMapStep;
		port_map_visible   = true;
		// The window is drawn the same way whichever test found it: the palette
		// is read off the frame itself, so the port keeps exactly one brightness
		// and cannot flash when the search and the kept offset take turns.
		port_map_measured = measure_port_palette(
		                           map, step_x, step_y, relation_window_of(),
		                           source, source_width,
		                           port_map_palette_pairs) ||
		                    !port_map_palette_pairs.empty();
		if (relations) {
			// The colours of the window are not the stored map's, because the game
			// either fades its palette in or uses a time of day between the stored
			// ones. The palette is therefore read off the frame itself, and the
			// artwork is drawn with those very colours.
		} else if (repeat) {
		} else {
			LOG_MSG("SEA2HD: Port map %u at tile %d,%d", map.index, step_x,
			        step_y);
		}
		return;
	}

	port_map_retry = PortMapRetryFrames;
}

// The artwork keeps the shape of every tile but not its brightness: the map is
// dithered, the artwork is not, and where the game draws black outlines the
// artwork averages a pale blue. Drawing the artwork as it is would lighten the
// whole port, in every time of day. The average colour of the artwork inside
// each flat colour of the map is therefore measured once and subtracted again,
// so the port keeps the brightness the game's palette gave it while the artwork
// only adds its detail.
void ensure_port_art_means(const PortMap& map,
                           const std::vector<uint32_t>& artwork)
{
	if (map.art_means_ready) {
		return;
	}
	const auto art_stride = PortMapSize * HdScale;
	std::unordered_map<uint32_t, std::array<double, 4>> sums = {};
	for (int y = 0; y < PortMapSize; y += 2) {
		const auto* base_row = map.pixels.data() +
		                       static_cast<size_t>(y) * PortMapSize;
		for (int x = 0; x < PortMapSize; x += 2) {
			const auto base = base_row[x] & 0x00ffffffu;
			auto& sum       = sums[base];
			sum[3] += 4.0;
			for (int dy = 0; dy < HdScale; dy += 2) {
				const auto* art_row = artwork.data() +
				        static_cast<size_t>(y) * HdScale * art_stride +
				        static_cast<size_t>(x) * HdScale +
				        static_cast<size_t>(dy) * art_stride;
				for (int dx = 0; dx < HdScale; dx += 2) {
					const auto art = art_row[dx];
					sum[0] += static_cast<double>((art >> 16) & 0xff);
					sum[1] += static_cast<double>((art >> 8) & 0xff);
					sum[2] += static_cast<double>(art & 0xff);
				}
			}
		}
	}
	auto& table = map.art_means;
	table.clear();
	for (const auto& [colour, sum] : sums) {
		if (sum[3] <= 0.0) {
			continue;
		}
		table[colour] = {static_cast<float>(sum[0] / sum[3]),
		                 static_cast<float>(sum[1] / sum[3]),
		                 static_cast<float>(sum[2] / sum[3])};
	}
	map.art_means_ready = true;
}

// Draws the window through the palette that was read off the same frame. A pixel
// is the map exactly when the palette turned its map colour into the colour the
// frame shows there, so the character, an item, a dialog or the pointer can never
// be painted over. The artwork keeps that colour and only adds its own detail on
// top of it, so the port looks the way the game's palette made it look.
void draw_port_map_measured(const PortMap& map,
                            const std::vector<uint32_t>& artwork,
                            const uint32_t* source, const int source_width,
                            uint32_t* destination, const int destination_stride)
{
	const auto& pairs = port_map_palette_pairs;
	// A map colour normally becomes exactly one screen colour. While the game
	// fades its palette in entry by entry, two of its entries hold the very same
	// map colour and then one of them is reached first: the same map pixel is
	// shown in either of the two colours, so both are looked up and the one the
	// frame really holds is used.
	const auto screen_colours_of = [&pairs](const uint32_t colour) {
		const auto first = std::lower_bound(
		        pairs.begin(), pairs.end(),
		        std::pair<uint32_t, uint32_t>{colour, 0u});
		auto last = first;
		while (last != pairs.end() && last->first == colour) {
			++last;
		}
		return std::make_pair(first, last);
	};
	ensure_port_art_means(map, artwork);
	const auto art_mean_of = [&map](const uint32_t colour) -> const float* {
		const auto it = map.art_means.find(colour);
		return it != map.art_means.end() ? it->second.data() : nullptr;
	};

	const auto art_stride = PortMapSize * HdScale;
	const auto channel    = [](const int value) {
		return static_cast<uint32_t>(std::clamp(value, 0, 255));
	};

	// Mark the pixels of a panel the game painted over the port. Only a pixel
	// that sits in a long flat run across *and* down is paper: every one of the
	// map's tiles is dithered, so the map never has such an area.
	auto* panel = port_map_panel.data();
	if (!port_map_panel_ready) {
		port_panel_mask(source, source_width, panel);
	}
	for (int ty = 0; ty < PortMapCells; ++ty) {
		for (int tx = 0; tx < PortMapCells; ++tx) {
			const auto source_x = PortMapWindowX + tx * PortMapStep;
			const auto source_y = PortMapWindowY + ty * PortMapStep;
			const auto map_x    = port_map_offset_x + tx * PortMapStep;
			const auto map_y    = port_map_offset_y + ty * PortMapStep;
			for (int y = 0; y < PortMapStep; ++y) {
				const auto* row = source +
				                  static_cast<size_t>(source_y + y) * source_width +
				                  source_x;
				const auto* base_row = map.pixels.data() +
				                       static_cast<size_t>(map_y + y) * PortMapSize +
				                       map_x;
				const auto* art_row = artwork.data() +
				                      static_cast<size_t>(map_y + y) * HdScale *
				                              art_stride +
				                      static_cast<size_t>(map_x) * HdScale;
				auto* out_row = destination +
				                static_cast<size_t>(source_y + y) * HdScale *
				                        destination_stride +
				                static_cast<size_t>(source_x) * HdScale;
				for (int x = 0; x < PortMapStep; ++x) {
					const auto base          = base_row[x] & 0x00ffffffu;
					const auto [first, last] = screen_colours_of(base);
					auto hit                 = last;
					for (auto it = first; it != last; ++it) {
						if (it->second == (row[x] & 0x00ffffffu)) {
							hit = it;
							break;
						}
					}
					if (hit == last) {
						continue;
					}
					const auto wants = hit->second;
					// A pixel of a panel over the port keeps the game's own
					// pixels, even where the paper happens to be one of the
					// map's colours.
					if ((panel[static_cast<size_t>(ty * PortMapStep + y) *
					                   PortMapWindowSize +
					           tx * PortMapStep + x] &
					     3) == 3) {
						continue;
					}
					const auto base_r    = static_cast<int>((base >> 16) & 0xff);
					const auto base_g    = static_cast<int>((base >> 8) & 0xff);
					const auto base_b    = static_cast<int>(base & 0xff);
					const auto screen_r  = static_cast<int>((wants >> 16) & 0xff);
					const auto screen_g  = static_cast<int>((wants >> 8) & 0xff);
					const auto screen_b  = static_cast<int>(wants & 0xff);
					const auto* mean     = art_mean_of(base);
					const auto mean_r    = mean ? static_cast<int>(mean[0] + 0.5f)
					                            : base_r;
					const auto mean_g    = mean ? static_cast<int>(mean[1] + 0.5f)
					                            : base_g;
					const auto mean_b    = mean ? static_cast<int>(mean[2] + 0.5f)
					                            : base_b;
					auto* block          = out_row + x * HdScale;
					const auto* art_block = art_row + x * HdScale;
					for (int dy = 0; dy < HdScale; ++dy) {
						auto* line = block +
						             static_cast<size_t>(dy) *
						                     destination_stride;
						const auto* art_line = art_block +
						                       static_cast<size_t>(dy) * art_stride;
						for (int dx = 0; dx < HdScale; ++dx) {
							const auto art = art_line[dx];
							const auto r   = channel(screen_r - mean_r +
							                         static_cast<int>((art >> 16) & 0xff));
							const auto g   = channel(screen_g - mean_g +
							                         static_cast<int>((art >> 8) & 0xff));
							const auto b   = channel(screen_b - mean_b +
							                         static_cast<int>(art & 0xff));
							line[dx] = (r << 16) | (g << 8) | b;
						}
					}
				}
			}
		}
	}
}

// Every cell the game did not take from the map is left exactly as the game
// drew it, so the character keeps walking over the artwork instead of through
// it. A cell that is mostly something else - a dialog, a label, the pointer -
// is skipped as a whole, so no map pixel leaks into a panel that happens to use
// one of its colours.
void draw_port_map(const uint32_t* source, const int source_width,
                   uint32_t* destination, const int destination_stride)
{
	port_map_drew_last = false;
	// 0 = the game's own pixels, 1 = artwork through the stored palette, 2 = the
	// artwork through the palette read off the frame. The port must never switch
	// between these from one frame to the next while the character walks, so
	// every switch is written out.
	auto state = 0;
	if (port_map_visible && port_map_selected >= 0) {
		const auto& art = port_map_art.find(
		        port_maps[static_cast<size_t>(port_map_selected)].index);
		if (art != port_map_art.end() && !art->second.empty()) {
			state = port_map_measured ? 2 : 1;
		}
	}

	if (!port_map_visible || port_map_selected < 0) {
		return;
	}
	const auto& map = port_maps[static_cast<size_t>(port_map_selected)];
	const auto found = port_map_art.find(map.index);
	if (found == port_map_art.end() || found->second.empty()) {
		return;
	}
	const auto& artwork = found->second;
	port_map_drew_last = true;
	if (port_map_measured && !port_map_palette_pairs.empty()) {
		draw_port_map_measured(map, artwork, source, source_width, destination,
		                       destination_stride);
		return;
	}
	const auto faded    = port_map_fade[0] < 0.999f ||
	                   port_map_fade[1] < 0.999f || port_map_fade[2] < 0.999f;
	// The time of day and, while the game fades its screen, the fade as well.
	const std::array<float, 3> shade = {map.gain[0] * port_map_fade[0],
	                                    map.gain[1] * port_map_fade[1],
	                                    map.gain[2] * port_map_fade[2]};
	const auto tinted   = faded || shade[0] < 0.999f || shade[1] < 0.999f ||
	                    shade[2] < 0.999f || shade[0] > 1.001f ||
	                    shade[1] > 1.001f || shade[2] > 1.001f;
	// The artwork was drawn for one time of day; the other three scale it the way
	// the game scales its own palette, so the port keeps its morning, evening and
	// night look instead of staying as bright as noon.
	const auto tint = [&shade](const uint32_t colour) {
		const auto r = std::min(255, static_cast<int>(((colour >> 16) & 0xff) *
		                                              shade[0]));
		const auto g = std::min(255, static_cast<int>(((colour >> 8) & 0xff) *
		                                              shade[1]));
		const auto b = std::min(255, static_cast<int>((colour & 0xff) * shade[2]));
		return static_cast<uint32_t>((r << 16) | (g << 8) | b);
	};
	const auto same_colour = [&shade, faded](const uint32_t actual,
	                                         const uint32_t expected) {
		if (!faded) {
			return port_colour(actual) == port_colour(expected);
		}
		const auto dr = static_cast<int>((actual >> 16) & 0xff) -
		                std::min(255,
		                         static_cast<int>(((expected >> 16) & 0xff) *
		                                          shade[0]));
		const auto dg = static_cast<int>((actual >> 8) & 0xff) -
		                std::min(255,
		                         static_cast<int>(((expected >> 8) & 0xff) *
		                                          shade[1]));
		const auto db = static_cast<int>(actual & 0xff) -
		                std::min(255,
		                         static_cast<int>((expected & 0xff) * shade[2]));
		return dr >= -14 && dr <= 14 && dg >= -14 && dg <= 14 && db >= -14 &&
		       db <= 14;
	};

	const auto art_stride = PortMapSize * HdScale;
	for (int ty = 0; ty < PortMapCells; ++ty) {
		for (int tx = 0; tx < PortMapCells; ++tx) {
			const auto source_x = PortMapWindowX + tx * PortMapStep;
			const auto source_y = PortMapWindowY + ty * PortMapStep;
			const auto map_x    = port_map_offset_x + tx * PortMapStep;
			const auto map_y    = port_map_offset_y + ty * PortMapStep;

			int same = 0;
			for (int y = 0; y < PortMapStep; ++y) {
				const auto* row = source +
				                  static_cast<size_t>(source_y + y) * source_width +
				                  source_x;
				const auto* expected = map.pixels.data() +
				                       static_cast<size_t>(map_y + y) * PortMapSize +
				                       map_x;
				for (int x = 0; x < PortMapStep; ++x) {
					same += same_colour(row[x], expected[x]) ? 1 : 0;
				}
			}
			const auto whole = same == PortMapStep * PortMapStep;
			if (!whole && same < PortMapPartialCell) {
				continue;
			}

			for (int y = 0; y < PortMapStep; ++y) {
				const auto* row = source +
				                  static_cast<size_t>(source_y + y) * source_width +
				                  source_x;
				const auto* expected = map.pixels.data() +
				                       static_cast<size_t>(map_y + y) * PortMapSize +
				                       map_x;
				const auto* art = artwork.data() +
				                  static_cast<size_t>(map_y + y) * HdScale *
				                          art_stride +
				                  map_x * HdScale;
				auto* out = destination +
				            static_cast<size_t>(source_y + y) * HdScale *
				                    destination_stride +
				            static_cast<size_t>(source_x) * HdScale;
				for (int x = 0; x < PortMapStep; ++x) {
					if (!whole && !same_colour(row[x], expected[x])) {
						continue;
					}
					auto* block = out + x * HdScale;
					const auto* art_block = art + x * HdScale;
					for (int dy = 0; dy < HdScale; ++dy) {
						auto* line = block +
						             static_cast<size_t>(dy) *
						                     destination_stride;
						const auto* art_line = art_block +
						                       static_cast<size_t>(dy) * art_stride;
						if (!tinted) {
							std::memcpy(line, art_line,
							            HdScale * sizeof(uint32_t));
							continue;
						}
						for (int dx = 0; dx < HdScale; ++dx) {
							line[dx] = tint(art_line[dx]);
						}
					}
				}
			}
		}
	}
}

std::array<float, 3> port_mean_colour(const std::vector<uint32_t>& pixels)
{
	double sum[3] = {0.0, 0.0, 0.0};
	for (const auto colour : pixels) {
		sum[0] += static_cast<double>((colour >> 16) & 0xff);
		sum[1] += static_cast<double>((colour >> 8) & 0xff);
		sum[2] += static_cast<double>(colour & 0xff);
	}
	const auto scale = pixels.empty()
	                         ? 0.0
	                         : 1.0 / static_cast<double>(pixels.size());
	return {static_cast<float>(sum[0] * scale),
	        static_cast<float>(sum[1] * scale),
	        static_cast<float>(sum[2] * scale)};
}

int port_map_index_of(const std::string& name)
{
	if (name.size() < 4) {
		return -1;
	}
	int index = 0;
	for (auto i = 0; i < 3; ++i) {
		const auto digit = name[static_cast<size_t>(i)];
		if (digit < '0' || digit > '9') {
			return -1;
		}
		index = index * 10 + (digit - '0');
	}
	return index;
}

// Loads one palette of a port map. The map exists once per time of day, because
// the game recolours the whole port as the day passes; the palette the artwork
// was drawn for is the reference that the others are scaled against.
bool load_port_map(const uint32_t index, const std::string& filename,
                   const bool reference)
{
	const auto path = (assets_original_root / "PORTMAP" / filename).string();

	auto* loaded = IMG_Load(path.c_str());
	if (!loaded) {
		LOG_WARNING("SEA2HD: Cannot load port map %s: %s", filename.c_str(),
		            IMG_GetError());
		return false;
	}
	auto* converted = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
	SDL_FreeSurface(loaded);
	if (!converted) {
		return false;
	}
	if (converted->w != PortMapSize || converted->h != PortMapSize) {
		LOG_WARNING("SEA2HD: Port map %s has invalid dimensions %dx%d",
		            filename.c_str(), converted->w, converted->h);
		SDL_FreeSurface(converted);
		return false;
	}

	PortMap map = {};
	map.index   = index;
	map.pixels.resize(static_cast<size_t>(PortMapSize) * PortMapSize);

	if (SDL_LockSurface(converted) != 0) {
		SDL_FreeSurface(converted);
		return false;
	}
	for (int y = 0; y < PortMapSize; ++y) {
		const auto* row = static_cast<const uint8_t*>(converted->pixels) +
		                  static_cast<size_t>(y) * converted->pitch;
		auto* out = map.pixels.data() + static_cast<size_t>(y) * PortMapSize;
		for (int x = 0; x < PortMapSize; ++x) {
			out[x] = (static_cast<uint32_t>(row[x * 4 + 0]) << 16) |
			         (static_cast<uint32_t>(row[x * 4 + 1]) << 8) |
			         static_cast<uint32_t>(row[x * 4 + 2]);
		}
	}
	SDL_UnlockSurface(converted);
	SDL_FreeSurface(converted);

	// The grid is what every frame is matched against, so the hashes are built
	// once here instead of on every frame.
	for (int cell_y = 0; cell_y < PortMapGridSize; ++cell_y) {
		for (int cell_x = 0; cell_x < PortMapGridSize; ++cell_x) {
			const auto* cell_pixels =
			        map.pixels.data() +
			        static_cast<size_t>(cell_y * PortMapStep) * PortMapSize +
			        cell_x * PortMapStep;
			const auto hash =
			        hash_port_cell(cell_pixels, PortMapSize);
			const auto cell = static_cast<uint16_t>(
			        cell_y * PortMapGridSize + cell_x);
			map.cells[cell] = hash;
			map.cell_index[hash].push_back(cell);

			std::array<uint64_t, PortMapRelationWords> relations = {};
			port_cell_relations(cell_pixels, PortMapSize, relations);
			const auto relation_hash = hash_port_relations(relations);
			map.relation_hashes[cell] = relation_hash;
			map.relation_index[relation_hash].push_back(cell);
		}
	}

	const auto mean = port_mean_colour(map.pixels);
	if (reference || port_map_palette.find(index) == port_map_palette.end()) {
		port_map_palette[index] = mean;
	} else {
		const auto& base = port_map_palette[index];
		for (auto i = 0; i < 3; ++i) {
			const auto channel = static_cast<size_t>(i);
			const auto ratio   = base[channel] > 1.0f
			                             ? mean[channel] / base[channel]
			                             : 1.0f;
			map.gain[channel]  = std::clamp(ratio, 0.30f, 1.60f);
		}
	}

	port_maps.push_back(std::move(map));
	return true;
}

// The artwork is one image for the whole port, whatever the time of day.
bool load_port_map_art(const uint32_t index)
{
	if (port_map_art.find(index) != port_map_art.end()) {
		return true;
	}

	char name[16] = {};
	std::snprintf(name, sizeof(name), "%03u.png", index);
	const auto path = (assets_root / "PORTMAP" / name).string();

	auto* loaded = IMG_Load(path.c_str());
	if (!loaded) {
		return false;
	}
	auto* art = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
	SDL_FreeSurface(loaded);
	const auto art_size = PortMapSize * HdScale;
	if (!art || art->w != art_size || art->h != art_size ||
	    SDL_LockSurface(art) != 0) {
		if (art) {
			SDL_FreeSurface(art);
		}
		LOG_WARNING("SEA2HD: Port map %u artwork is missing or unusable", index);
		return false;
	}

	auto& pixels = port_map_art[index];
	pixels.resize(static_cast<size_t>(art_size) * art_size);
	for (int y = 0; y < art_size; ++y) {
		const auto* row = static_cast<const uint8_t*>(art->pixels) +
		                  static_cast<size_t>(y) * art->pitch;
		auto* out = pixels.data() + static_cast<size_t>(y) * art_size;
		for (int x = 0; x < art_size; ++x) {
			out[x] = (static_cast<uint32_t>(row[x * 4 + 0]) << 16) |
			         (static_cast<uint32_t>(row[x * 4 + 1]) << 8) |
			         static_cast<uint32_t>(row[x * 4 + 2]);
		}
	}
	SDL_UnlockSurface(art);
	SDL_FreeSurface(art);
	LOG_MSG("SEA2HD: Loaded port map %u artwork", index);
	return true;
}

// ---------------------------------------------------------------
// 商店内景图（方案 B：区域重采样）
//
// 进入港口商店时，左上角那幅“货架 + 店主”的画并不是任何一个资源文件里能
#pragma endregion

// ============================================================================
// 模块 6 · 内景高清素材、图层占位与场景图
// 图层占位声明、PNG 载入、场景调色板、内景图绘制与预载。
// ============================================================================
#pragma region Module 6 - Interior HD assets and scene art
// 直接取到的位图：CHAR / KAO / PORTCHIP 以及所有 DAT 都对不上（运行时解包
// 缓冲区已经逐字节核对过）。所以按方案 B 处理：把该区域从截帧里放大 4 倍，
// 运行时再用截帧的低清版本逐像素校验——只有当前帧确实属于这张画的像素才换
// 成高清，别的建筑、被指针或对话框盖住的位置都保持游戏原样。
namespace {

// 外框以内还有一圈纯黑/纯蓝的底图抖动（约 10 像素宽），那是地图透过精灵
// 空白处露出来的，不属于场景本身。剔除后场景为 (104,56) 136x112（宽高都是
// 8 的倍数，与游戏素材的常规尺寸对齐）。
constexpr int ShopPictureX      = 104;
constexpr int ShopPictureY      = 56;
constexpr int ShopPictureWidth  = 136;
constexpr int ShopPictureHeight = 112;
// 单个像素允许的偏差（三通道绝对差之和）。
constexpr int ShopPictureTolerance = 12;
// 内景只有 8~10 种颜色，留一点余量。
constexpr int ShopPictureMaxPalette = 16;
// 淡入到一半时同一种颜色会在两个相邻亮度之间抖动，两种都算这张画。
constexpr int ShopPictureMaxClassColors     = 2;
constexpr int ShopPictureSecondColorPercent = 15;
// 参考图的每种颜色在当前帧里都要有对应的主导颜色，且彼此不重复：淡入只是
// 把整份调色板换成另一组颜色，颜色之间的一一对应不会变。港口地图、载入
// 进度表这类画面里大量不同的参考色会落到同一个颜色上，据此排除。
constexpr int ShopPictureMinExplainedPercent  = 70;
constexpr int ShopPictureMinClassAgreePercent = 75;
constexpr int ShopPictureMinDistinctColors    = 3;
// 淡入最初几级亮度会把调色板量化到很粗的网格，几种相邻的参考色落到同一个
// 更暗的颜色上；空白的黑屏则只剩一种颜色。还剩两种以上颜色就算有结构，
// 配合 explained/agree 已足以证明"这就是这张画"。
constexpr int ShopPictureMinCollapsedColors   = 2;

// 整屏界面（航海 / 港口等，FRAMES 目录）：640x400。游戏把这块内容画在
// VGA 帧 y=40..439（640x480 缓冲上下各留 40 行黑边；内景落点 (104,56) 的
// 实测反证：56 - 40 = 16，正是 640x400 内容区里内景的真实行号）。
constexpr int FramePictureX      = 0;
constexpr int FramePictureY      = 40;
constexpr int FramePictureWidth  = 640;
constexpr int FramePictureHeight = 400;
// 整屏底图的匹配方式与内景完全一致：不看色调，只看"这一格是否仍属于参考图
// 里它那个颜色类"。整屏底图也是 16 色画面，换调色板、淡入都只是每个类整体
// 换成另一种颜色，像素结构不变，所以逐像素比 RGB 一定失败。
// 一个类还没有学到本色（或换场景、淡入后本色消失）时，只有这一帧的主色占比
// 达到这个值才重新学习，避免把覆盖物零星的颜色学成本色。
constexpr int FrameClassTrustPercent = 50;
// 一帧画面最多出现多少种不同颜色。整屏底图是 16 色 VGA 画面，换调色板、
// 淡入都只是把 16 个槽位整体换色，不同颜色的种数不会变。留一点余量。
// 只有真的做直方图才知道每个类的主色：按"扫描时先遇到哪两种颜色"占槽，
// 属性面板/头像这类覆盖物会在很早的像素上把槽位占满，把真正的主导色挤掉。
constexpr int FrameScreenColors = 32;
// 每个参考颜色类记住几种调色板颜色。海面动画一般只在少数几个调色板槽位
// 之间轮转，记住轮转范围即可；留足余量后，淡入过程中的连续变色也覆盖得住。
constexpr int FrameClassColors = 6;
// 平均亮度低于这个值（0..255）视为淡入起点/纯黑：没有可替换的内容。
constexpr int FramePictureDarkLuma = 6;
// HD 图至少要有这么多比例的不透明像素才加载：刚建的空白画布不该参与绘制。
constexpr int FramePictureMinCoverPercent = 5;

struct ScenePictureArt {
	std::string name           = {};
	// 这张参考图来自哪个目录（SHOP / SCENES / FRAMES / NEWGAME / MAINMENU），
	// 场景识别据此区分同为整屏图的港口 / 航海 / 新游戏 / 主界面。
	std::string folder         = {};
	// 参考图在 640x480 VGA 帧里的位置与尺寸。内景 = (104,56) 136x112；
	// 整屏界面 = (0,40) 640x400。
	int x      = 0;
	int y      = 0;
	int width  = 0;
	int height = 0;
	// true = 整屏界面（FRAMES）：HD 图的 alpha 通道同时充当识别掩码与绘制
	// 掩码，不走内景那套调色板分组识别。
	bool masked = false;
	// true = 只作场景识别基准，不绘制：可以没有同名高清图。
	bool recognize_only = false;
	// true = 不做颜色类学习与逐格守卫：识别到场景后直接整屏贴高清底图。
	// 用于航海界面——进入场景时整屏由游戏重画，不存在被对话框压住的情况。
	bool direct_paste = false;
	// 低清参考缺失时不再丢弃这张图，而是在第一次进入对应场景时从一帧干净
	// 的游戏画面自举出参考图（颜色类、逐格 reference 全部来自实机）。
	bool bootstrap_pending = false;
	uint8_t bootstrap_frames    = 0;
	uint16_t bootstrap_waited   = 0;
	uint32_t bootstrap_checksum = 0;
	std::vector<uint32_t> low  = {};
	std::vector<uint32_t> high = {};
	// masked 模式专用：每个低清格里 HD 图不透明（alpha>=50%）的像素数，
	// 加载时统计一次，识别与绘制共用。
	std::vector<uint8_t> cell_opaque = {};
	// 低清参考的调色板与逐像素颜色编号，识别按颜色分组而不是逐像素比 RGB。
	std::vector<uint32_t> palette      = {};
	std::vector<uint8_t> classes       = {};
	std::vector<uint32_t> class_pixels = {};
	// 整屏底图的学习结果：每个参考颜色类最近见过的几种当前调色板颜色。
	//
	// 地图是静态的，但它的调色板会动：淡入、换场景是整份调色板换色，海面
	// 这类动画则是调色板在几个槽位之间轮转。只记"上一次的本色"时，调色板
	// 一转，这个类当场对不上，整块掉回低清，下一帧再对回来——看上去就是
	// 颜色不断改变的高频闪烁。记一小段历史（环形缓冲）就能让轮转范围内的
	// 每个颜色都仍然算作这个类，画面稳定。
	std::array<std::array<uint32_t, FrameClassColors>, ShopPictureMaxPalette>
	        class_colors      = {};
	std::array<uint8_t, ShopPictureMaxPalette> class_color_count = {};
	std::array<uint8_t, ShopPictureMaxPalette> class_color_next  = {};
};

std::vector<ScenePictureArt> scene_pictures   = {};
bool scene_pictures_attempted                 = false;

// 本帧命中的内景小画（SCENES），供场景识别读取。
const ScenePictureArt* scene_picture_art = nullptr;

// 建筑内景锁定：内景固定在 (104,56)、进建筑后直到下一次场景切换（黑屏）
// 都不会变化。匹配到一次且颜色变换回到恒等后，后续帧不再重新识别/遍历
// SCENES 图，只按锁定时记录的色块颜色逐像素贴高清。
struct BuildingLockedInterior {
	const ScenePictureArt* art = nullptr;
	int class_count = 0;
	std::array<std::array<uint32_t, ShopPictureMaxClassColors>,
	           ShopPictureMaxPalette>
	        class_colors = {};
	std::array<std::array<int, ShopPictureMaxClassColors>, ShopPictureMaxPalette>
	        class_counts = {};
};
BuildingLockedInterior building_locked_interior = {};

// 本帧已经被高清素材（立绘、内景小画）占据的源像素。
//
// 本帧被第1层判定为"仍是底图本身"的格子（belongs 通过）。海面波动、
// 调色板轮转会让这些格子与自举快照不同，但它们不是窗口内容；第2层
// window_restore_pixels() 据此保留高清，不再把底图误恢复成 4 倍原像素。
std::array<uint8_t, VgaWidth * VgaHeight> frame_map_keep = {};

// 本帧由"整块高清美术"占据的源像素（目前是建筑内景小画）。
// 这些像素与底图参考必然不同，但它们是高清素材本身，第2层恢复时绝不能退回
// 4 倍原像素。它与 frame_map_keep 分开：港口整幅框体做全屏恢复时不再相信
// frame_map_keep（对话框纸色也会被颜色类判成底图），只相信这里和立绘掩码。
std::array<uint8_t, VgaWidth * VgaHeight> frame_hd_art = {};

// 本帧底图参考（低清）里每一格的原始像素。只有被 art.low 覆盖到的格子
// valid=1。用它回答一个很具体的问题：这一格画面和参考底图逐像素相同吗？
// 相同就说明游戏根本没在这格上重画任何东西，即使窗口 / 候选矩形把它标成
// "被遮挡"，底层也照样可以换高清——残留低清的本质就是把这些没被改动的
// 底图格当成遮挡停画了。
std::array<uint32_t, VgaWidth * VgaHeight> frame_reference_low   = {};
std::array<uint8_t, VgaWidth * VgaHeight> frame_reference_valid = {};

// 第3层（主菜单 / 计算器）与第4层（是否选择框）的占位矩形。
//
// 这两层一定盖在所有低层之上，所以底层在那块矩形里画什么都会被盖掉。提前
// 登记后，第1层底图遇到占位格就不再跑颜色类投票 / belongs() / 逐格守卫，
// 直接铺高清底图（保留上层素材透明处的底色），省掉整块区域的逐像素判定。
// 占位只是性能提示：即便判断偏保守（多占或少占），画面结果不变。
struct LayerClaimRect {
	int x      = 0;
	int y      = 0;
	int width  = 0;
	int height = 0;
};
constexpr size_t MaxLayerClaims = 8;
std::array<LayerClaimRect, MaxLayerClaims> layer_claims = {};
size_t layer_claim_count                             = 0;

void clear_layer_claims()
{
	layer_claim_count = 0;
}

void add_layer_claim(const int x, const int y, const int width, const int height)
{
	if (layer_claim_count >= layer_claims.size() || width <= 0 || height <= 0) {
		return;
	}
	layer_claims[layer_claim_count++] = LayerClaimRect{x, y, width, height};
}

// 遮挡判定的帧签名。逐窗口的"这块写入是不是真的压在框体上"判定要按每 2
// 像素采样、并对每个采样点做同色连续长度扫描，是底图管线上最重的一块。
// 源帧里这张底图的区域、窗口集合与指针位置都没变时，判定结果必然相同，
// 直接复用上一帧的结论，整块扫描一次都不做。
std::vector<uint32_t> overlay_signature_pixels;
const uint32_t* overlay_signature_art = nullptr;
uint64_t overlay_signature_windows    = 0;
uint32_t overlay_signature_pointer    = 0xffffffffu;
bool overlay_signature_valid         = false;

// 窗口集合（含先后次序与候选）的哈希：任何窗口进出、位置或批次变化都要
// 让签名失效，否则会拿旧结论去判新窗口。
uint64_t window_set_hash()
{
	uint64_t hash = 1469598103934665603ull;
	const auto mix = [&hash](const uint64_t value) {
		hash ^= value;
		hash *= 1099511628211ull;
	};
	mix(frame_base_batch);
	mix(frame_base_known ? 1u : 0u);
	mix(window_rect_count);
	for (size_t i = 0; i < window_rect_count; ++i) {
		const auto& w = window_rects[i];
		mix(static_cast<uint64_t>(static_cast<uint32_t>(w.x)) << 40 |
		    static_cast<uint64_t>(static_cast<uint32_t>(w.y)) << 28 |
		    static_cast<uint64_t>(static_cast<uint32_t>(w.width)) << 16 |
		    static_cast<uint64_t>(static_cast<uint32_t>(w.height)));
		mix(w.order);
		mix(w.batch);
		mix(w.lost_frames);
	}
	for (const auto& candidate : window_candidates) {
		if (!candidate.used) {
			continue;
		}
		mix(static_cast<uint64_t>(static_cast<uint32_t>(candidate.x0)) << 48 |
		    static_cast<uint64_t>(static_cast<uint32_t>(candidate.y0)) << 32 |
		    static_cast<uint64_t>(static_cast<uint32_t>(candidate.x1)) << 16 |
		    static_cast<uint64_t>(static_cast<uint32_t>(candidate.y1)));
		mix(candidate.batch);
	}
	mix(layer_claim_count);
	for (size_t i = 0; i < layer_claim_count; ++i) {
		const auto& c = layer_claims[i];
		mix(static_cast<uint64_t>(static_cast<uint32_t>(c.x)) << 40 |
		    static_cast<uint64_t>(static_cast<uint32_t>(c.y)) << 28 |
		    static_cast<uint64_t>(static_cast<uint32_t>(c.width)) << 16 |
		    static_cast<uint64_t>(static_cast<uint32_t>(c.height)));
	}
	return hash;
}

// 读成合成用的 BGRX 布局（r<<16 | g<<8 | b）。
bool load_shop_png(const std::string& path, const int width, const int height,
                   std::vector<uint32_t>& pixels)
{
	auto* loaded = IMG_Load(path.c_str());
	if (!loaded) {
		return false;
	}
	auto* converted = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
	SDL_FreeSurface(loaded);
	if (!converted || converted->w != width || converted->h != height ||
	    SDL_LockSurface(converted) != 0) {
		if (converted) {
			SDL_FreeSurface(converted);
		}
		return false;
	}
	pixels.resize(static_cast<size_t>(width) * height);
	for (int y = 0; y < height; ++y) {
		const auto* row = static_cast<const uint8_t*>(converted->pixels) +
		                  static_cast<size_t>(y) * converted->pitch;
		auto* out = pixels.data() + static_cast<size_t>(y) * width;
		for (int x = 0; x < width; ++x) {
			out[x] = (static_cast<uint32_t>(row[x * 4 + 0]) << 16) |
			         (static_cast<uint32_t>(row[x * 4 + 1]) << 8) |
			         static_cast<uint32_t>(row[x * 4 + 2]);
		}
	}
	SDL_UnlockSurface(converted);
	SDL_FreeSurface(converted);
	return true;
}

// 同上，但保留 alpha（0xAARRGGBB）。整屏界面（FRAMES）的 HD 图用 alpha
// 当掩码：alpha >= 50% 的像素才参与识别与绘制，中央动态窗口、文字格保持
// alpha = 0 就完全交给游戏原样。
bool load_picture_png_rgba(const std::string& path, const int width,
                           const int height, std::vector<uint32_t>& pixels)
{
	auto* loaded = IMG_Load(path.c_str());
	if (!loaded) {
		return false;
	}
	auto* converted = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
	SDL_FreeSurface(loaded);
	if (!converted || converted->w != width || converted->h != height ||
	    SDL_LockSurface(converted) != 0) {
		if (converted) {
			SDL_FreeSurface(converted);
		}
		return false;
	}
	pixels.resize(static_cast<size_t>(width) * height);
	for (int y = 0; y < height; ++y) {
		const auto* row = static_cast<const uint8_t*>(converted->pixels) +
		                  static_cast<size_t>(y) * converted->pitch;
		auto* out = pixels.data() + static_cast<size_t>(y) * width;
		for (int x = 0; x < width; ++x) {
			out[x] = (static_cast<uint32_t>(row[x * 4 + 3]) << 24) |
			         (static_cast<uint32_t>(row[x * 4 + 0]) << 16) |
			         (static_cast<uint32_t>(row[x * 4 + 1]) << 8) |
			         static_cast<uint32_t>(row[x * 4 + 2]);
		}
	}
	SDL_UnlockSurface(converted);
	SDL_FreeSurface(converted);
	return true;
}

// 把低清参考拆成“调色板 + 每像素颜色编号”。内景是 16 色画面，颜色种类很少，
// 这个表同时用于识别和绘制。
void build_scene_palette(ScenePictureArt& art)
{
	art.palette.clear();
	art.class_pixels.clear();
	art.classes.assign(art.low.size(), 0);

	for (std::size_t i = 0; i < art.low.size(); ++i) {
		const auto pixel = art.low[i] & 0x00ffffffu;
		auto index = 0;
		while (index < static_cast<int>(art.palette.size()) &&
		       art.palette[index] != pixel) {
			++index;
		}
		if (index == static_cast<int>(art.palette.size())) {
			if (art.palette.size() >= ShopPictureMaxPalette) {
				// 不是预期中的低清 16 色参考图，放弃这张。
				art.palette.clear();
				art.classes.clear();
				art.class_pixels.clear();
				return;
			}
			art.palette.push_back(pixel);
			art.class_pixels.push_back(0);
		}
		art.classes[i] = static_cast<uint8_t>(index);
		++art.class_pixels[index];
	}
}

// 目录约定：低清参考放在 assets/original，高清替换图放在 assets/hd 的相同
// 相对路径下，文件名一致（不高清时只保留 original 里的那张）：
//   assets/original/<目录>/<名字>.png   游戏原始分辨率（引擎识别基准）
//   assets/hd/<目录>/<名字>.png         4 倍高清图
// SHOP / SCENES：内景小画 136x112，落点 (104,56)，HD 不带 alpha。
// FRAMES：整屏界面 640x400，落点 (0,40)，HD 必须带 alpha——alpha >= 50%
// 的像素才参与识别与绘制，中央动态窗口保持 alpha = 0。运行时有编码的
// 文字由字形管线重画，文字区可以是原版色平涂（不要烘焙字）。
// 目录里有多少对就加载多少张，互不干扰；同名只取先扫描到的。
struct SceneFolderSpec {
	const char* name;
	int x;
	int y;
	int width;
	int height;
	bool masked;
	// true = 只作场景识别基准，不绘制（允许没有同名高清图）。
	bool recognize_only;
	// true = 低清参考可以缺失；缺失时以高清图为准建条目，进场景后自举参考。
	bool low_optional;
	// 只加载目录里这个文件名（例如 GRAPH 目录只收赌博底图 graph-027）；
	// nullptr 表示加载目录里的全部图片。
	const char* only_name;
};

constexpr SceneFolderSpec SceneFolders[] = {
        {"SCENES", ShopPictureX, ShopPictureY,
         ShopPictureWidth, ShopPictureHeight, false, false, false, nullptr},
        {"FRAMES", FramePictureX, FramePictureY,
         FramePictureWidth, FramePictureHeight, true, false, true, nullptr},
        // 新游戏选人界面底图（GRAPH2 记录 1）：整屏 640x400，落在 (0,40)。
        // 6 个头像框由游戏在底图之后画，高清图里对应的黑框会被逐格比对
        // 自动跳过。
        {"NEWGAME", FramePictureX, FramePictureY,
         FramePictureWidth, FramePictureHeight, true, false, false, nullptr},
        // 酒馆赌博场景（二十一点 / 骰子）的整屏底图：GRAPH/graph-027，
        // 640x400，落在 (0,40)。GRAPH 目录其余是窗口/插画，不归底图管线，
        // 因此用 only_name 只收这一张。
        {"GRAPH", FramePictureX, FramePictureY,
         FramePictureWidth, FramePictureHeight, true, false, false,
         "graph-027-640x400.png"},
};

void preload_scene_pictures()
{
	if (scene_pictures_attempted) {
		return;
	}
	scene_pictures_attempted = true;

	std::vector<std::string> seen = {};
	for (const auto& folder : SceneFolders) {
		const auto dir    = assets_original_root / folder.name;
		const auto hd_dir = assets_root / folder.name;
		std::error_code dir_error;
		std::vector<std::string> names = {};
		if (std::filesystem::is_directory(dir, dir_error)) {
			std::error_code list_error;
			for (const auto& file :
			     std::filesystem::directory_iterator(dir, list_error)) {
				names.push_back(file.path().filename().string());
			}
			if (list_error) {
				continue;
			}
		} else if (!folder.low_optional) {
			continue;
		}
		// 低清参考可选的目录（FRAMES）以高清图为准：高清图在、低清图不在时
		// 仍然建条目，等进场景后从屏幕自举参考图。
		if (folder.low_optional) {
			std::error_code hd_error;
			if (std::filesystem::is_directory(hd_dir, hd_error)) {
				std::error_code list_error;
				for (const auto& file :
				     std::filesystem::directory_iterator(hd_dir, list_error)) {
					const auto name = file.path().filename().string();
					if (std::find(names.begin(), names.end(), name) ==
					    names.end()) {
						names.push_back(name);
					}
				}
			}
		}
		if (names.empty()) {
			continue;
		}
		std::sort(names.begin(), names.end());

		// 目录里若有 graph-* 解包基准，就只用它们：这些是游戏原始资源，
		// 与运行画面的区别只在色调，识别更可靠；同一画面的旧截图基准留着
		// 会造成两张图重复命中。
		bool graph_only = false;
		for (const auto& name : names) {
			if (name.rfind("graph-", 0) == 0) {
				graph_only = true;
				break;
			}
		}

		constexpr const char* PngSuffix = ".png";
		constexpr size_t PngSuffixLen   = 4;
		for (const auto& name : names) {
			if (graph_only && name.rfind("graph-", 0) != 0) {
				continue;
			}
			if (name.size() <= PngSuffixLen ||
			    name.compare(name.size() - PngSuffixLen, PngSuffixLen, PngSuffix) != 0) {
				continue;
			}
			if (folder.only_name != nullptr && name != folder.only_name) {
				continue;
			}
			ScenePictureArt art = {};
			art.name = name.substr(0, name.size() - PngSuffixLen);
			if (std::find(seen.begin(), seen.end(), art.name) != seen.end()) {
				continue;
			}
			art.folder     = folder.name;
			art.x          = folder.x;
			art.y          = folder.y;
			art.width      = folder.width;
			art.height     = folder.height;
			art.masked     = folder.masked;
			art.recognize_only = folder.recognize_only;
			// 航海整屏底图直接贴：不依赖低清参考，也不做颜色类匹配。
			art.direct_paste = art.masked && art.folder == "FRAMES" &&
			                   art.name == "sea";
			const auto low_path  = (dir / name).string();
			const auto high_path = (hd_dir / name).string();
			// 只识别不绘制的参考图没有同名高清图也能加载。
			bool high_ok = true;
			if (!art.recognize_only) {
				// 没有同名高清替换图时保持游戏原画面，不当成错误。
				if (!std::filesystem::is_regular_file(high_path)) {
					continue;
				}
				high_ok = art.masked
				                  ? load_picture_png_rgba(high_path,
				                                          art.width * HdScale,
				                                          art.height * HdScale,
				                                          art.high)
				                  : load_shop_png(high_path,
				                                  art.width * HdScale,
				                                  art.height * HdScale,
				                                  art.high);
			}
			if (!high_ok) {
				LOG_WARNING("SEA2HD: Scene picture %s has no usable HD art",
				            art.name.c_str());
				continue;
			}
			std::error_code low_error;
			const bool low_ok =
			        std::filesystem::is_regular_file(low_path, low_error) &&
			        load_shop_png(low_path, art.width, art.height, art.low);
			if (!low_ok && !art.direct_paste) {
				if (!folder.low_optional || art.recognize_only) {
					LOG_WARNING(
					        "SEA2HD: Scene picture %s is missing or unusable",
					        art.name.c_str());
					continue;
				}
				// 低清参考缺失：进场景后从一帧干净画面自举参考图。
				art.bootstrap_pending = true;
				LOG_MSG("SEA2HD: Scene picture %s has no low-res reference; "
				        "will bootstrap from the screen",
				        art.name.c_str());
			}
			// 整屏底图与内景一样按"参考调色板颜色类"匹配：换调色板时只是每个
			// 类换一种颜色，结构不变，识别与绘制都不该依赖具体色调。
			if (!art.bootstrap_pending && !art.direct_paste) {
				build_scene_palette(art);
				if (art.palette.size() < ShopPictureMinDistinctColors) {
					LOG_WARNING(
					        "SEA2HD: Scene picture %s has no usable palette",
					        art.name.c_str());
					continue;
				}
			}
			if (art.masked) {
				// 统计每个低清格的不透明像素数（识别与绘制共用），并要求
				// 覆盖率达到下限：刚起稿的近空白画布不该参与识别。
				art.cell_opaque.assign(
				        static_cast<size_t>(art.width) * art.height, 0);
				if (art.recognize_only) {
					// 只作识别基准：整屏都参与结构匹配，没有可绘制的高清图。
					std::fill(art.cell_opaque.begin(), art.cell_opaque.end(),
					          static_cast<uint8_t>(HdScale * HdScale));
				} else {
				const int high_stride = art.width * HdScale;
				std::size_t opaque_total = 0;
				for (int cy = 0; cy < art.height; ++cy) {
					for (int cx = 0; cx < art.width; ++cx) {
						auto count = 0;
						for (int dy = 0; dy < HdScale; ++dy) {
							const auto* hrow =
							        art.high.data() +
							        static_cast<size_t>(
							                cy * HdScale + dy) *
							                high_stride +
							        cx * HdScale;
							for (int dx = 0; dx < HdScale; ++dx) {
								if ((hrow[dx] >> 24) >= 128) {
									++count;
								}
							}
						}
						art.cell_opaque[static_cast<size_t>(cy) *
				                                art.width +
				                        cx] = static_cast<uint8_t>(count);
						opaque_total += count;
					}
				}
				const auto pixel_total =
				        static_cast<std::size_t>(art.width) * art.height *
				        HdScale * HdScale;
				if (opaque_total * 100 <
				    pixel_total * FramePictureMinCoverPercent) {
					LOG_WARNING("SEA2HD: Frame art %s is only %d%% opaque, skipped",
					            art.name.c_str(),
					            static_cast<int>(opaque_total * 100 / pixel_total));
					continue;
				}
				}
			}
			LOG_MSG("SEA2HD: Loaded scene picture %s", art.name.c_str());
			seen.push_back(art.name);
			scene_pictures.push_back(std::move(art));
		}
	}
}

void draw_scene_picture(const ScenePictureArt& art, const uint32_t* source,
                        const int source_width, uint32_t* destination,
                        const int destination_stride)
{
	if (source_width != VgaWidth) {
		return;
	}

	const auto row_at = [&](const int y) {
		return source + static_cast<size_t>(art.y + y) * source_width + art.x;
	};

	// 进入建筑时画面是从黑屏淡入的，但淡入不是“整块乘一个亮度”：游戏把整份
	// 调色板逐级换成更暗的颜色，16 色画面里同一种颜色会在所有位置一起变成另
	// 一种颜色。逐像素比 RGB 在淡入中段只能对上一小半，要等画面几乎全亮才认
	// 得出这张画，屏幕上就会先露出原图。这里改按颜色分组识别：
	//   每种参考颜色在当前帧里都有一个对应的主导颜色、彼此不重复，且覆盖率
	//   足够高，就认为这块是这张画——淡入到任何阶段都成立。
	// 识别之后再用这些颜色对应关系拟合一个整体亮度变换，把高清图一起压暗；
	// 淡入走完时变换回到 1，自动变回原样拷贝。
	const auto class_count = static_cast<int>(art.palette.size());
	if (class_count < ShopPictureMinDistinctColors ||
	    class_count > ShopPictureMaxPalette) {
		return;
	}

	std::array<std::array<uint32_t, ShopPictureMaxClassColors>,
	           ShopPictureMaxPalette>
	        class_colors = {};
	std::array<std::array<int, ShopPictureMaxClassColors>, ShopPictureMaxPalette>
	        class_counts = {};

	for (int y = 0; y < art.height; ++y) {
		const auto* srow = row_at(y);
		const auto* crow = art.classes.data() +
		                   static_cast<size_t>(y) * art.width;
		for (int x = 0; x < art.width; ++x) {
			const auto color = srow[x] & 0x00ffffffu;
			auto& colors     = class_colors[crow[x]];
			auto& counts     = class_counts[crow[x]];
			if (counts[0] == 0) {
				colors[0] = color;
				counts[0] = 1;
			} else if (colors[0] == color) {
				++counts[0];
			} else if (counts[1] == 0) {
				colors[1] = color;
				counts[1] = 1;
			} else if (colors[1] == color) {
				++counts[1];
			}
		}
	}

	int explained = 0;
	int agree     = 0;
	std::array<uint32_t, ShopPictureMaxPalette> dominant = {};
	for (auto c = 0; c < class_count; ++c) {
		auto& colors = class_colors[c];
		auto& counts = class_counts[c];
		if (counts[1] > counts[0]) {
			std::swap(colors[0], colors[1]);
			std::swap(counts[0], counts[1]);
		}
		dominant[c] = colors[0];
		explained += counts[0];
		if (static_cast<uint32_t>(counts[0]) * 2 >= art.class_pixels[c]) {
			++agree;
		}
	}

	// 最能说明“这就是这张画”的是每种参考颜色都变成了各自不同的颜色：淡入只
	// 是换调色板，颜色之间的一一对应不会消失；港口地图、载入进度表这类画面
	// 会把大量参考颜色并成同一个颜色，正好排除。
	int distinct = 0;
	for (auto c = 0; c < class_count; ++c) {
		auto seen = false;
		for (auto d = 0; d < c; ++d) {
			if (dominant[c] == dominant[d]) {
				seen = true;
				break;
			}
		}
		if (!seen) {
			++distinct;
		}
	}

	// 淡入的中途亮度会把几种相邻的参考色并成同一个颜色，一一对应必然不成立，
	// 可画面确实就是这张画。这时改用另一条判据：每种参考色仍然各自占住一个
	// 色块（explained/agree 照旧），而且整张画还比参考调色板暗（淡入没走完）。
	// 以前这里用"每个通道都很暗"的固定上限，淡到一半（例如 160/255）既没有
	// 一一对应、又超过上限，会白等好几帧；逐通道也和淡入的伽马曲线对不上。
	// 只比整幅图的最高亮度：亮的对话框、面板会把纸色推到参考亮度之上，
	// 仍旧被挡住。
	bool fade_mapping = true;
	int brightest_current = 0;
	int brightest_reference = 0;
	for (auto c = 0; c < class_count; ++c) {
		const auto current = dominant[c];
		for (auto channel = 0; channel < 3; ++channel) {
			const auto shift = channel * 8;
			brightest_current = std::max(
			        brightest_current,
			        static_cast<int>((current >> shift) & 0xff));
			brightest_reference = std::max(
			        brightest_reference,
			        static_cast<int>((art.palette[c] >> shift) & 0xff));
		}
	}
	if (brightest_current > brightest_reference + ShopPictureTolerance) {
		fade_mapping = false;
	}

	const int total = art.width * art.height;
	const bool mapped = distinct == class_count ||
	                    (distinct >= ShopPictureMinCollapsedColors && fade_mapping);
	if (!mapped || explained * 100 < total * ShopPictureMinExplainedPercent ||
	    agree * 100 < class_count * ShopPictureMinClassAgreePercent) {
		return;
	}

	// 识别通过：记下本帧命中的内景，场景识别据此判定"建筑内"。
	// draw_scene_pictures 每帧开头会清掉。
	scene_picture_art = &art;

	FitSums sums = {};
	for (auto c = 0; c < class_count; ++c) {
		const auto weight = class_counts[c][0];
		if (weight <= 0) {
			continue;
		}
		const auto stored = art.palette[c];
		const auto actual = class_colors[c][0];
		for (auto channel = 0; channel < 3; ++channel) {
			const auto shift    = channel * 8;
			const auto stored_v = (stored >> shift) & 0xff;
			const auto actual_v = (actual >> shift) & 0xff;
			sums.stored[channel] += static_cast<uint64_t>(stored_v) * weight;
			sums.actual[channel] += static_cast<uint64_t>(actual_v) * weight;
			sums.stored_sq[channel] += static_cast<uint64_t>(stored_v) * stored_v *
			                           weight;
			sums.stored_act[channel] += static_cast<uint64_t>(stored_v) *
			                            actual_v * weight;
		}
		sums.samples += static_cast<uint64_t>(weight);
	}
	auto fit = solve_fit(sums);
	// 纯黑（淡入的起点）没有可替换的内容：拟合出的增益接近 0，画出来还是黑的。
	if (fit[0].gain < 0.02 && fit[1].gain < 0.02 && fit[2].gain < 0.02) {
		return;
	}
	const bool identity = std::abs(fit[0].gain - 1.0) < 0.001 &&
	                      std::abs(fit[1].gain - 1.0) < 0.001 &&
	                      std::abs(fit[2].gain - 1.0) < 0.001 &&
	                      std::abs(fit[0].offset) < 0.5 &&
	                      std::abs(fit[1].offset) < 0.5 &&
	                      std::abs(fit[2].offset) < 0.5;
	if (identity) {
		building_locked_interior.art         = &art;
		building_locked_interior.class_count = class_count;
		building_locked_interior.class_colors = class_colors;
		building_locked_interior.class_counts = class_counts;
	}
	const auto modulate = [&fit](const uint32_t pixel) {
		uint32_t out = pixel & 0xff000000u;
		for (auto channel = 0; channel < 3; ++channel) {
			const auto shift  = channel * 8;
			const auto value  = static_cast<int>((pixel >> shift) & 0xff);
			const auto scaled = static_cast<int>(
			        std::lround(fit[channel].gain * value +
			                    fit[channel].offset));
			out |= static_cast<uint32_t>(std::clamp(scaled, 0, 255)) << shift;
		}
		return out;
	};

	// 绘制时的逐像素判定：像素的颜色必须落在它所属色块当前的颜色上。
	// 淡入抖动时一个色块会同时出现两个相邻亮度，两个都接受。
	const auto belongs = [&](const uint8_t cls, const uint32_t color) {
		const auto& colors     = class_colors[cls];
		const auto& counts     = class_counts[cls];
		const auto class_total = static_cast<int>(art.class_pixels[cls]);
		for (auto k = 0; k < ShopPictureMaxClassColors; ++k) {
			if (counts[k] == 0) {
				continue;
			}
			// 只偶尔出现的颜色是指针、对话框边缘之类的杂色，不算这张画。
			if (k > 0 && counts[k] * 100 <
			                     class_total * ShopPictureSecondColorPercent) {
				continue;
			}
			int difference = 0;
			for (auto channel = 0; channel < 3; ++channel) {
				const auto shift = channel * 8;
				const auto a     = static_cast<int>((color >> shift) & 0xff);
				const auto b     = static_cast<int>((colors[k] >> shift) & 0xff);
				difference += a > b ? a - b : b - a;
			}
			if (difference <= ShopPictureTolerance) {
				return true;
			}
		}
		return false;
	};

	// 逐像素替换：属于这张画的才写高清，暗处的高清像素也跟着同一个变换压暗；
	// 指针、对话框覆盖处保持原样。
	const int high_stride = art.width * HdScale;
	for (int y = 0; y < art.height; ++y) {
		const auto* srow =
		        source + static_cast<size_t>(art.y + y) * source_width +
		        art.x;
		const auto* crow = art.classes.data() +
		                   static_cast<size_t>(y) * art.width;
		const auto* hrow = art.high.data() +
		                   static_cast<size_t>(y * HdScale) * high_stride;
		auto* drow = destination +
		             static_cast<size_t>(art.y + y) * HdScale *
		                     destination_stride +
		             art.x * HdScale;
		for (int x = 0; x < art.width; ++x) {
			if (!belongs(crow[x], srow[x])) {
				continue;
			}
			// 这一格已经换成内景高清美术。登记到 frame_hd_art，window_restore
			// 才会保留它；不能记进 frame_map_keep —— 港口整幅框体做全屏恢复时
			// 会忽略 frame_map_keep（对话框纸色也会被颜色类判成底图）。
			{
				const int sx = art.x + x;
				const int sy = art.y + y;
				if (sx >= 0 && sx < VgaWidth && sy >= 0 && sy < VgaHeight) {
					frame_hd_art[static_cast<size_t>(sy) * VgaWidth + sx] = 1;
				}
			}
			const auto* tile = hrow + x * HdScale;
			if (!identity) {
				auto* block = drow + x * HdScale;
				for (int dy = 0; dy < HdScale; ++dy) {
					auto* out = block +
					            static_cast<size_t>(dy) * destination_stride;
					const auto* src = tile +
					                  static_cast<size_t>(dy) * high_stride;
					for (int dx = 0; dx < HdScale; ++dx) {
						out[dx] = modulate(src[dx]);
					}
				}
				continue;
			}
			for (int dy = 0; dy < HdScale; ++dy) {
				std::memcpy(drow + static_cast<size_t>(dy) * destination_stride +
		                            x * HdScale,
		                    tile + static_cast<size_t>(dy) * high_stride,
		                    HdScale * sizeof(uint32_t));
			}
		}
	}
}

// 建筑内景已锁定后的快速绘制：不再做颜色统计/匹配，只按锁定时的色块颜色
// 判断当前像素是否仍属于内景（指针、面板、淡出覆盖处自动跳过），贴上高清。
void draw_scene_picture_cached(const uint32_t* source, const int source_width,
                               uint32_t* destination,
                               const int destination_stride)
{
	const auto& locked = building_locked_interior;
	if (locked.art == nullptr || source_width != VgaWidth) {
		return;
	}
	const auto& art = *locked.art;
	scene_picture_art = &art;
	const auto belongs = [&](const uint8_t cls, const uint32_t color) {
		const auto& colors     = locked.class_colors[cls];
		const auto& counts     = locked.class_counts[cls];
		const auto class_total = static_cast<int>(art.class_pixels[cls]);
		for (auto k = 0; k < ShopPictureMaxClassColors; ++k) {
			if (counts[k] == 0) {
				continue;
			}
			if (k > 0 && counts[k] * 100 <
			                     class_total * ShopPictureSecondColorPercent) {
				continue;
			}
			int difference = 0;
			for (auto channel = 0; channel < 3; ++channel) {
				const auto shift = channel * 8;
				const auto a     = static_cast<int>((color >> shift) & 0xff);
				const auto b     = static_cast<int>((colors[k] >> shift) & 0xff);
				difference += a > b ? a - b : b - a;
			}
			if (difference <= ShopPictureTolerance) {
				return true;
			}
		}
		return false;
	};

	const int high_stride = art.width * HdScale;
	for (int y = 0; y < art.height; ++y) {
		const auto* srow =
		        source + static_cast<size_t>(art.y + y) * source_width + art.x;
		const auto* crow = art.classes.data() +
		                   static_cast<size_t>(y) * art.width;
		const auto* hrow = art.high.data() +
		                   static_cast<size_t>(y * HdScale) * high_stride;
		auto* drow = destination +
		             static_cast<size_t>(art.y + y) * HdScale * destination_stride +
		             art.x * HdScale;
		for (int x = 0; x < art.width; ++x) {
			if (!belongs(crow[x], srow[x])) {
				continue;
			}
			const int sx = art.x + x;
			const int sy = art.y + y;
			if (sx >= 0 && sx < VgaWidth && sy >= 0 && sy < VgaHeight) {
				frame_hd_art[static_cast<size_t>(sy) * VgaWidth + sx] = 1;
			}
			const auto* tile = hrow + x * HdScale;
			for (int dy = 0; dy < HdScale; ++dy) {
				std::memcpy(drow + static_cast<size_t>(dy) * destination_stride +
		                            x * HdScale,
		                    tile + static_cast<size_t>(dy) * high_stride,
		                    HdScale * sizeof(uint32_t));
			}
		}
	}
}

// ---------------------------------------------------------------
// 整屏界面（FRAMES 目录）：航海 / 港口等 640x400 界面框的高清替换。
//
// 与内景不同，整屏画面颜色远超 16 色，调色板分组识别不适用。改用 HD 图的
// alpha 通道当掩码：alpha >= 50% 的低清格才是"这张图负责的区域"（边框、
// 面板、装饰）；中央动态窗口保持 alpha = 0，完全交给游戏原样。
//
// 不再逐帧识别"这是哪张界面"：场景由 classify_scene() 定案，定案后直接画
// 当前场景那一张。每帧只做两件事：第一遍拟合"参考色 → 当前色"的整体亮度
// 变换（淡入时整份调色板一起压暗，高清图要跟着压）；第二遍逐格用预测色核对，
// 对不上说明被菜单高亮、对话框或指针盖住，那一格保持游戏原样。
// ---------------------------------------------------------------
// 游戏自己把箭头画进帧缓冲（奶白填充 + 黑描边），驱动那边没有可用的光标
// 掩码；但光标位置仍能从 INT 33h 状态直接读到。箭头像素和参考低清图不一样，
// 所以在指针方框内保留这些像素，仍与参考一致的像素照常换高清。
struct PointerGuard {
	uint16_t x     = 0;
	uint16_t y     = 0;
	bool available = false;

	PointerGuard()
	{
		available = MOUSEDOS_GetCursorPosition(x, y);
	}

	bool inside(const int x_fb, const int y_fb) const
	{
		return available &&
		       inside_pointer_box(x_fb, y_fb, static_cast<int>(x),
		                          static_cast<int>(y));
	}

	// 叠加绘制专用：只覆盖箭头本体，不碰周围的面板/文字。
	bool inside_draw(const int x_fb, const int y_fb) const
	{
		if (!available) {
			return false;
		}
		const int box_left = static_cast<int>(x) - PointerDrawSlack;
		const int box_top  = static_cast<int>(y) - PointerDrawSlack;
		return x_fb >= box_left && x_fb < box_left + PointerDrawWidth &&
		       y_fb >= box_top && y_fb < box_top + PointerDrawHeight;
	}
};

#pragma endregion

// ============================================================================
// 模块 7 · 指针覆盖与参考距离
// 像素参考距离、指针像素登记、指针覆盖绘制与遮挡更新。
// ============================================================================
#pragma region Module 7 - Pointer overlay and reference distance
int reference_distance(const uint32_t a, const uint32_t b)
{
	int distance = 0;
	for (int shift = 0; shift < 24; shift += 8) {
		distance += std::abs(static_cast<int>((a >> shift) & 0xff) -
		                     static_cast<int>((b >> shift) & 0xff));
	}
	return distance;
}

// ---------------------------------------------------------------
// 指针叠加
//
// 箭头是游戏画进帧缓冲的，所以它只能"从低清源里贴回去"。但贴回必须发生在
// 所有高清层（面板、窗口、文字、数字、立绘……）之后，否则就会像普通图层一样
// 被后画的东西盖住，或者反过来盖坏别的层。这里拆成两步：
//   1. 绘制阶段只登记候选像素（与参考图不同的箭头描边）；
//   2. 合成最后统一按登记表把源像素 4 倍覆盖上去。
// 这样指针永远在最上层，且不参与任何遮挡/叠加判定。
// ---------------------------------------------------------------
std::array<uint8_t, static_cast<size_t>(VgaWidth) * VgaHeight>
        pointer_overlay_mask = {};

// 本帧登记过的指针像素下标。掩码仍保留（clear_pointer_notes 按矩形清），
// 但绘制与逐帧清零都只遍历这份列表，不再全屏扫描 640x400。
std::vector<uint32_t> pointer_notes;

void note_pointer_pixel(const int x, const int y)
{
	if (x >= 0 && x < VgaWidth && y >= 0 && y < VgaHeight) {
		const auto index = static_cast<size_t>(y) * VgaWidth + x;
		if (pointer_overlay_mask[index] == 0) {
			pointer_overlay_mask[index] = 1;
			pointer_notes.push_back(static_cast<uint32_t>(index));
		}
	}
}

// 后画的整块美术（计算器等 GRAPH 图）会完全盖住底层面板。面板那一遍是按
// "和面板参考图不同"来猜箭头的，可在这块区域里源像素和面板参考本来就完全
// 不同，整个指针框都会被登记，贴回去就是一大块低清残影。所以整块美术落地
// 时先把该矩形内的登记清空，再由它自己按"和自己参考图不同"重新登记箭头。
void clear_pointer_notes(const int x, const int y, const int width,
                         const int height)
{
	const int x0 = std::max(0, x);
	const int y0 = std::max(0, y);
	const int x1 = std::min(VgaWidth, x + width);
	const int y1 = std::min(VgaHeight, y + height);
	for (int py = y0; py < y1; ++py) {
		auto* row =
		        pointer_overlay_mask.data() + static_cast<size_t>(py) * VgaWidth;
		for (int px = x0; px < x1; ++px) {
			row[px] = 0;
		}
	}
}

void draw_pointer_overlay(const uint32_t* source, const int source_width,
                          uint32_t* destination, const int destination_stride)
{
	if (source_width != VgaWidth) {
		return;
	}
	for (const auto index : pointer_notes) {
		// clear_pointer_notes() 在帧内会按矩形清掩码，列表里的旧条目跳过。
		if (pointer_overlay_mask[index] == 0) {
			continue;
		}
		const int x = static_cast<int>(index % VgaWidth);
		const int y = static_cast<int>(index / VgaWidth);
		const auto color =
		        source[static_cast<size_t>(y) * source_width + x] & 0x00ffffffu;
		auto* out = destination +
		            static_cast<size_t>(y * HdScale) * destination_stride +
		            x * HdScale;
		for (int dy = 0; dy < HdScale; ++dy) {
			auto* row = out + static_cast<size_t>(dy) * destination_stride;
			for (int dx = 0; dx < HdScale; ++dx) {
				row[dx] = color;
			}
		}
	}
}

// ---------------------------------------------------------------
// 游戏自带指针的还原（航海等"直贴"场景）
//
// 这些场景里游戏隐藏了 DOS 光标、箭头是游戏自己画进帧缓冲的，所以拿不到
// 驱动掩码。但指针位置仍然可靠（INT 33h 驱动状态）。做法是：指针明显移动
// 后，对比"上一帧旧箭头位置"和"当前帧同一位置"的低清像素——箭头移走、该处
// 恢复成背景，发生变化的那些像素就是箭头轮廓。只学一次，之后每帧按驱动
// 位置把这份轮廓贴合到高清最上层，不做逐帧图像识别。
// ---------------------------------------------------------------
bool frame_used_direct_paste = false;

constexpr int PtrProbeSlack  = 4;
constexpr int PtrProbeWidth  = 40;
constexpr int PtrProbeHeight = 40;

struct GamePointerBox {
	int bx = -PtrProbeSlack; // 包围框左上角，相对热点
	int by = -PtrProbeSlack;
	int bw = PtrProbeWidth;
	int bh = PtrProbeHeight;
};

GamePointerBox game_pointer_box = {};
std::vector<uint32_t> game_pointer_prev_frame;
int game_pointer_prev_x      = 0;
int game_pointer_prev_y      = 0;
bool game_pointer_prev_valid = false;

// 游戏自带指针（航海等直贴场景）：位置来自 INT 33h 驱动，样式与偏移随位置
// 变化，所以每帧刷新一次箭头包围框再整框贴回。刷新靠差分——指针移动足够远后，
// 上一帧新位置还是背景、这一帧是箭头，差分范围即当前箭头的范围。差分只用来
// 求框、不逐像素判轮廓，因此不会出现"与背景同色的边缘被切掉"的残缺。
void update_game_pointer(const uint32_t* source, const int source_width,
                         const int hx, const int hy)
{
	const auto frame_pixels = static_cast<size_t>(source_width) * VgaHeight;
	const auto snapshot = [&] {
		game_pointer_prev_frame.assign(source, source + frame_pixels);
		game_pointer_prev_x     = hx;
		game_pointer_prev_y     = hy;
		game_pointer_prev_valid = true;
	};

	// 移动不够远时旧框会和新框重叠，差分会被旧箭头污染，所以跳过刷新。
	const bool moved_far =
	        !game_pointer_prev_valid ||
	        std::abs(hx - game_pointer_prev_x) >= PtrProbeWidth ||
	        std::abs(hy - game_pointer_prev_y) >= PtrProbeHeight;

	if (moved_far) {
		if (!game_pointer_prev_valid ||
		    game_pointer_prev_frame.size() != frame_pixels) {
			snapshot();
		} else {
			const int ox = hx - PtrProbeSlack;
			const int oy = hy - PtrProbeSlack;
			int min_dx = PtrProbeWidth;
			int max_dx = -1;
			int min_dy = PtrProbeHeight;
			int max_dy = -1;
			int changed = 0;
			for (int dy = 0; dy < PtrProbeHeight; ++dy) {
				const int py = oy + dy;
				if (py < 0 || py >= VgaHeight) {
					continue;
				}
				for (int dx = 0; dx < PtrProbeWidth; ++dx) {
					const int px = ox + dx;
					if (px < 0 || px >= source_width) {
						continue;
					}
					const auto idx = static_cast<size_t>(py) * source_width + px;
					if (game_pointer_prev_frame[idx] != source[idx]) {
						min_dx = std::min(min_dx, dx);
						max_dx = std::max(max_dx, dx);
						min_dy = std::min(min_dy, dy);
						max_dy = std::max(max_dy, dy);
						++changed;
					}
				}
			}
			constexpr int max_changed =
			        PtrProbeWidth * PtrProbeHeight * 3 / 4;
			if (changed >= 4 && changed <= max_changed && max_dx >= 0) {
				constexpr int expand = 2;
				int bw = (max_dx - min_dx + 1) + expand * 2;
				int bh = (max_dy - min_dy + 1) + expand * 2;
				if (bw > PtrProbeWidth) {
					bw = PtrProbeWidth;
				}
				if (bh > PtrProbeHeight) {
					bh = PtrProbeHeight;
				}
				game_pointer_box.bx = (min_dx - PtrProbeSlack) - expand;
				game_pointer_box.by = (min_dy - PtrProbeSlack) - expand;
				game_pointer_box.bw = bw;
				game_pointer_box.bh = bh;
			}
			snapshot();
		}
	}

	// 整框从低清帧贴回：框内所有像素照搬，箭头轮廓一定完整。
	const int ox = hx + game_pointer_box.bx;
	const int oy = hy + game_pointer_box.by;
	for (int dy = 0; dy < game_pointer_box.bh; ++dy) {
		for (int dx = 0; dx < game_pointer_box.bw; ++dx) {
			note_pointer_pixel(ox + dx, oy + dy);
		}
	}
}

#pragma endregion

// ============================================================================
// 模块 8 · 主合成（第 1 层高清底图）
// draw_frame_picture：自举低清参考、第 1 层底图合成、文字/数字格重绘。
// ============================================================================
#pragma region Module 8 - Main composite (layer 1 background)
void draw_frame_picture(ScenePictureArt& art, const uint32_t* source,
                        const int source_width, uint32_t* destination,
                        const int destination_stride)
{
	if (source_width != VgaWidth || art.cell_opaque.empty()) {
		return;
	}
	// 只作识别基准的参考图不参与绘制。
	if (art.recognize_only) {
		return;
	}

	// 指针位置直接取自 INT 33h 驱动状态，不做任何图像识别。
	const PointerGuard pointer;

	const int width   = art.width;
	const int height  = art.height;
	const auto row_at = [&](const int y) {
        return source + static_cast<size_t>(art.y + y) * source_width + art.x;
	};
	const auto luma_of = [](const uint32_t c) {
		return (c >> 16 & 0xff) * 299u + (c >> 8 & 0xff) * 587u +
		       (c & 0xff) * 114u;
	};

	// 低清参考缺失时的自举：港口/海面界面是静态的，进场景后游戏会把它整屏
	// 重画一遍。等到"没有任何有效窗口 + 连续两帧画面完全一致"的那一帧，就把
	// 当前画面当成参考图。这样既不需要 assets/original 里的截图，也天然避开
	// 了淡入中、半绘制、以及叠着对话框的帧。
	if (art.bootstrap_pending) {
		bool clean = true;
		for (size_t i = 0; i < window_rect_count; ++i) {
			const auto& window = window_rects[i];
			if (window.lost_frames != 0) {
				continue;
			}
			if (frame_base_known && window.batch < frame_base_batch) {
				continue;
			}
			clean = false;
			break;
		}
		// 自举只能发生在已经稳定的港口/海面场景。原代码只在计算校验和时
		// 排除建筑，却没有排除后面的稳定计数和参考图截取：于是进入建筑后
		// 即使 scene_in_building 已经为真，checksum 仍会一直保持 0，连续
		// 8 帧后反而把建筑里的菜单画面学成港口底图参考。这正是一两秒后
		// 原底图繁体字开始穿透菜单的来源。
		if (scene_in_building || scene_probe_pending || building_probe_frames > 0) {
			clean = false;
		}
		uint32_t checksum = 2166136261u;
		if (clean) {
			for (int y = 0; y < height; ++y) {
				const auto* srow = row_at(y);
				const auto* crow = art.cell_opaque.data() +
				                   static_cast<size_t>(y) * width;
				for (int x = 0; x < width; x += 2) {
					if (crow[x] < HdScale * HdScale / 2) {
						continue;
					}
					checksum = (checksum ^ (srow[x] & 0x00ffffffu)) *
					           16777619u;
				}
			}
		}
		if (clean) {
			++art.bootstrap_waited;
			if (checksum == art.bootstrap_checksum) {
				++art.bootstrap_frames;
			} else {
				art.bootstrap_checksum = checksum;
				art.bootstrap_frames   = 1;
			}
		} else {
			art.bootstrap_checksum = 0;
			art.bootstrap_frames   = 0;
			art.bootstrap_waited   = 0;
		}
		// 连续 8 帧逐像素一致才算"画面已经画完"。淡入时游戏逐档改调色板，
		// 暗色档位可能被连续保持两三帧，只等两三帧会把暗屏当成参考图。
		if (clean && art.bootstrap_frames >= 8) {
			art.low.assign(static_cast<size_t>(width) * height, 0);
			for (int y = 0; y < height; ++y) {
				std::copy_n(row_at(y), width,
				            art.low.begin() + static_cast<size_t>(y) * width);
			}
			// 文字格、数字格里的具体字符会随游戏进行而变，不能烘进参考图：
			// 用这一格自己的底色填平，字符形状就不会被当成底图结构。这些
			// 格子在后面的文字/数字管线里反正会被整格重画。
			const auto flatten_cell = [&](const int cx, const int cy,
			                              const int cw, const int ch) {
				std::array<uint32_t, FrameScreenColors> colors = {};
				std::array<int, FrameScreenColors> counts    = {};
				int count = 0;
				for (int y = std::max(0, cy);
				     y < std::min(height, cy + ch); ++y) {
					for (int x = std::max(0, cx);
					     x < std::min(width, cx + cw); ++x) {
						const auto color =
						        art.low[static_cast<size_t>(y) * width + x] &
						        0x00ffffffu;
						auto slot = 0;
						while (slot < count && colors[slot] != color) {
							++slot;
						}
						if (slot == count) {
							if (count >= FrameScreenColors) {
								continue;
							}
							colors[count++] = color;
						}
						++counts[slot];
					}
				}
				if (count == 0) {
					return;
				}
				auto best = 0;
				for (auto i = 1; i < count; ++i) {
					if (counts[i] > counts[best]) {
						best = i;
					}
				}
				const auto fill = colors[best] & 0x00ffffffu;
				for (int y = std::max(0, cy);
				     y < std::min(height, cy + ch); ++y) {
					for (int x = std::max(0, cx);
					     x < std::min(width, cx + cw); ++x) {
						art.low[static_cast<size_t>(y) * width + x] = fill;
					}
				}
			};
			// 文字格、数字格的坐标是内容坐标（不含顶部 40 像素黑边）。
			// 不再识别、保留底图里的"美术字"：那些文字本质上是图画，若作为
			// 参考文字留在这里，后面会把原底图的字形带进窗口合成，形成穿透。
			for (const auto& cell : text_cells) {
				flatten_cell(cell.x - art.x, ContentYOffset + cell.y - art.y,
				             TextGlyphWidth, TextGlyphHeight);
			}
			for (const auto& cell : ascii_cells) {
				flatten_cell(cell.x - art.x,
				             ContentYOffset + cell.y - art.y,
				             AsciiGlyphWidth, AsciiGlyphHeight);
			}
			build_scene_palette(art);
			// 港口/海面框体是满 16 色调色板；淡入中的暗屏、建筑内景等画面
			// 颜色会明显变少。用"接近满调色板"当最后一道门，免得把暗屏或
			// 别的界面当成参考图。
			if (art.palette.size() + 2 >= ShopPictureMaxPalette) {
				art.bootstrap_pending = false;
				LOG_MSG("SEA2HD: Bootstrapped scene reference %s from screen",
				        art.name.c_str());
			} else {
				// 这一帧不可用：清掉，下一帧重新等。
				art.low.clear();
				art.palette.clear();
				art.classes.clear();
				art.class_pixels.clear();
				art.bootstrap_frames   = 0;
				art.bootstrap_waited   = 0;
				art.bootstrap_checksum = 0;
			}
		}
	}
	if (art.low.empty() && !art.direct_paste) {
		return;  // 自举还没成功：这一帧保持游戏原像素
	}

	// 记下这张底图的参考像素，供下面"被标成遮挡、其实没被改动"的格子照常
	// 换高清，也供 window_restore_pixels 判断哪些像素才是真的被重画过。
	if (!art.low.empty()) {
		for (int y = 0; y < height; ++y) {
			const int sy = art.y + y;
			if (sy < 0 || sy >= VgaHeight) {
				continue;
			}
			for (int x = 0; x < width; ++x) {
				const int sx = art.x + x;
				if (sx < 0 || sx >= VgaWidth) {
					continue;
				}
				const auto index = static_cast<size_t>(sy) * VgaWidth + sx;
				frame_reference_low[index] =
				        art.low[static_cast<size_t>(y) * width + x];
				frame_reference_valid[index] = 1;
			}
		}
	}

	// 游戏内窗口（对话框、面板）的矩形来自 VGA 写追踪，见 window_rects：
	// 那是"游戏自己写了哪块显存"的直接证据，与颜色无关。整块矩形直接排除，
	// 那里的界面被压住了，画高清只会把对话框糊掉。
	static std::vector<uint8_t> window_mask;
	window_mask.assign(static_cast<size_t>(width) * height, 0);
	// 还没登记成窗口的候选单独一张掩码。候选只是"这里写了一块"的猜测，
	// 开合动画、指针划过的轨迹都会生成候选；它们不该像真窗口那样否决
	// "这一格仍是底图"的记账，否则候选矩形里被游戏顺手重画的底图会在恢复
	// 阶段整块退回 4 倍原始像素——资料框还没展开，下面的底图就已经变低清。
	static std::vector<uint8_t> candidate_mask;
	candidate_mask.assign(static_cast<size_t>(width) * height, 0);
	const auto mask_rect = [&](std::vector<uint8_t>& mask, const int x0,
	                           const int y0, const int x1, const int y1) {
		const int cx0 = std::max(0, x0 - WindowOcclusionMargin);
		const int cy0 = std::max(0, y0 - WindowOcclusionMargin);
		const int cx1 = std::min(width, x1 + WindowOcclusionMargin);
		const int cy1 = std::min(height, y1 + WindowOcclusionMargin);
		if (cx1 <= cx0 || cy1 <= cy0) {
			return;
		}
		for (int y = cy0; y < cy1; ++y) {
			auto* row = mask.data() + static_cast<size_t>(y) * width;
			std::fill(row + cx0, row + cx1, static_cast<uint8_t>(1));
		}
	};
	for (size_t i = 0; i < window_rect_count; ++i) {
		const auto& window = window_rects[i];
		// 这一帧边框已经对不上、正在等第二次确认的窗口不再采信。
		if (window.lost_frames != 0) {
			continue;
		}
		// 比最近一次整屏框体重绘更早批次的写入，已经被那次重绘覆盖。同一批的
		// 写入是框体之后画的：游戏先铺整屏框体、再画侧边菜单，批次号相等，
		// 所以这里必须用"批次号小于"而不是"小于等于"。
		if (frame_base_known && window.batch < frame_base_batch) {
			continue;
		}
		// 是/否框不是游戏窗口，而是第4层覆盖物（高清素材整块不透明、最后绘制）。
		// 把它排除出窗口掩码有两个作用：盒区内的底图仍可登记 frame_map_keep，
		// 第2层恢复时就有"保留高清"的依据；同时它的 +3px 外扩不再否决盒边一圈
		// 的底图记账（那一圈正是开框时掉高清的位置）。
		if (sea2_yesno_rect_close_to(window.x, window.y, window.width,
		                             window.height)) {
			continue;
		}
		mask_rect(window_mask, window.x - art.x, window.y - art.y,
		          window.x - art.x + window.width,
		          window.y - art.y + window.height);
	}
	// 还没满登记年龄的候选也先排除，否则窗口刚画出来的那几帧会被当成界面。
	// 整屏重绘同样会形成候选，那不是窗口，按登记时的尺寸上限挡掉。
	for (const auto& candidate : window_candidates) {
		if (!candidate.used) {
			continue;
		}
		if (frame_base_known && candidate.batch < frame_base_batch) {
			continue;
		}
		const int cw = candidate.x1 - candidate.x0 + 1;
		const int ch = candidate.y1 - candidate.y0 + 1;
		if (cw * 100 >= VgaWidth * WindowMaxScreenPercent &&
		    ch * 100 >= VgaHeight * WindowMaxScreenPercent) {
			continue;
		}
		mask_rect(candidate_mask, candidate.x0 - art.x, candidate.y0 - art.y,
		          candidate.x1 + 1 - art.x, candidate.y1 + 1 - art.y);
	}

	// 第3/4层占位格。这些格子一定会被上层整块盖掉，这里不必判定归属，
	// 后面直接铺高清底图（上层素材透明处正好露出高清底色）。没有占位时
	// 整块掩码都不建，newgame 等场景零开销。
	static std::vector<uint8_t> claim_mask;
	if (layer_claim_count > 0) {
		claim_mask.assign(static_cast<size_t>(width) * height, 0);
		for (size_t i = 0; i < layer_claim_count; ++i) {
			const auto& claim = layer_claims[i];
			const int cx0 = std::max(0, claim.x - art.x);
			const int cy0 = std::max(0, claim.y - art.y);
			const int cx1 = std::min(width, claim.x - art.x + claim.width);
			const int cy1 = std::min(height, claim.y - art.y + claim.height);
			for (int y = cy0; y < cy1; ++y) {
				auto* row = claim_mask.data() + static_cast<size_t>(y) * width;
				std::fill(row + cx0, row + cx1, static_cast<uint8_t>(1));
			}
		}
	} else {
		claim_mask.clear();
	}

	// 航海整屏底图：识别定案后直接贴，不做颜色类学习与逐格守卫。进入场景
	// 时游戏会把整屏框体重画一遍，这一帧不可能有对话框/菜单压住；之后出现
	// 的窗口由 window_mask 排除，window_restore_pixels() 负责还原游戏像素。
	if (art.direct_paste) {
		static bool direct_logged = false;
		const int direct_stride   = width * HdScale;
		for (int y = 0; y < height; ++y) {
			const auto* crow = art.cell_opaque.data() +
			                   static_cast<size_t>(y) * width;
			const auto* hrow = art.high.data() +
			                   static_cast<size_t>(y * HdScale) *
			                           direct_stride;
			auto* drow = destination +
			             static_cast<size_t>(art.y + y) * HdScale *
			                     destination_stride +
			             art.x * HdScale;
			for (int x = 0; x < width; ++x) {
				if (crow[x] < HdScale * HdScale / 2) {
					continue;
				}
				// 第1层不看覆盖关系：窗口矩形内也照画高清底图，由第2层
				// window_restore_pixels() 把真正被重画的像素盖回去。
				const auto* tile = hrow + x * HdScale;
				auto* block      = drow + x * HdScale;
				for (int dy = 0; dy < HdScale; ++dy) {
					const auto* src =
					        tile + static_cast<size_t>(dy) * direct_stride;
					auto* out = block +
					            static_cast<size_t>(dy) *
					                    destination_stride;
					for (int dx = 0; dx < HdScale; ++dx) {
						if ((src[dx] >> 24) >= 128) {
							out[dx] = src[dx] & 0x00ffffffu;
						}
					}
				}
			}
		}
		frame_used_direct_paste = true;
		if (!direct_logged) {
			direct_logged = true;
		}
		return;
	}

	// 收集这一帧实际用到的颜色，同时按参考调色板的颜色类建直方图。
	// 旧实现先整屏扫一遍收集颜色、再整屏扫一遍统计，两遍都是 640x400；这里
	// 合成一遍：新颜色只可能出现在它首次出现的像素之后，所以按同一扫描顺序
	// 边发现边累计，得到的槽位与直方图和两遍写法完全一致。
	const int class_count = static_cast<int>(art.palette.size());
	std::array<uint32_t, FrameScreenColors> screen_colors = {};
	int screen_color_count                               = 0;
	int covered                                          = 0;
	uint64_t screen_luma                                 = 0;
	// 每个类的主导色必须靠全图统计得出：若按"扫描时先遇到的两种颜色"占槽，
	// 属性面板 / 头像这些在扫描早期出现的覆盖物会把槽位占满，把真正的本色
	// 挤掉，可信度就会凭空塌掉，整片区域掉回低清。
	std::array<std::array<int, FrameScreenColors>, ShopPictureMaxPalette> hist = {};
	// 每一类这一帧实际看到的像素数。可信度必须相对"看得到的部分"算：
	// 否则属性面板一打开，被盖住一角的类整类被判不可信，整片区域掉低清。
	std::array<int, ShopPictureMaxPalette> class_seen = {};

	// 颜色 -> 槽位的微型哈希。整屏只有 16 种颜色，逐像素线性查找十几个槽位
	// 是这条管线最热的循环；开放寻址后通常一两次探测就命中。
	constexpr int ColorSlotTableSize = 64;
	std::array<uint32_t, ColorSlotTableSize> slot_key = {};
	std::array<int, ColorSlotTableSize> slot_value     = {};
	slot_value.fill(-1);
	const auto color_slot = [&](const uint32_t color) {
		auto index = static_cast<int>((color * 2654435761u) >> 26) &
		             (ColorSlotTableSize - 1);
		while (slot_value[index] >= 0 && slot_key[index] != color) {
			index = (index + 1) & (ColorSlotTableSize - 1);
		}
		return index;
	};

	for (int y = 0; y < height; ++y) {
		const auto* srow = row_at(y);
		const auto* crow = art.cell_opaque.data() +
		                   static_cast<size_t>(y) * width;
		const auto* cls = art.classes.data() + static_cast<size_t>(y) * width;
		for (int x = 0; x < width; ++x) {
			if (crow[x] < HdScale * HdScale / 2) {
				continue;
			}
			const auto color  = srow[x] & 0x00ffffffu;
			const auto cls_id = cls[x];
			++class_seen[cls_id];
			screen_luma += luma_of(color);
			++covered;
			const auto index = color_slot(color);
			auto slot        = slot_value[index];
			if (slot < 0) {
				if (screen_color_count >= FrameScreenColors) {
					continue;
				}
				slot = screen_color_count++;
				slot_key[index]     = color;
				slot_value[index]   = slot;
				screen_colors[slot] = color;
			}
			++hist[cls_id][slot];
		}
	}

	// 接近纯黑：没有可替换的内容。
	if (covered == 0 ||
	    screen_luma < static_cast<uint64_t>(FramePictureDarkLuma) * covered) {
		return;
	}

	// 覆盖物颜色：底图的一种颜色只会出现在它自己那一类里，而属性面板 /
	// 对话框是整块盖在底图上的，它的纸色会同时落进很多个参考颜色类。
	// 这类颜色成片出现时不画高清、也不参与学习；否则参考图里恰好也用这个
	// 颜色的那一类会把高清画到面板上——这正是属性框上那块"穿透"。
	constexpr int FrameOverlayColorClasses = 3;
	constexpr int FrameOverlayColorPercent = 10;
	// 覆盖物颜色至少连续这么多个像素（同一行）才算"成片"的覆盖物。属性框
	// 纸面是几十上百像素宽的整块；地图上与它同色的细节只有一两个像素。
	constexpr int FrameOverlayRunLength = 8;
	std::array<bool, FrameScreenColors> overlay_color = {};
	int overlay_count = 0;
	for (auto slot = 0; slot < screen_color_count; ++slot) {
		auto classes = 0;
		for (auto c = 0; c < class_count; ++c) {
			if (class_seen[c] > 0 &&
			    hist[c][slot] * 100 >= class_seen[c] * FrameOverlayColorPercent) {
				++classes;
			}
		}
		overlay_color[slot] = classes >= FrameOverlayColorClasses;
		if (overlay_color[slot]) {
			++overlay_count;
		}
	}

	// 学习：把每个类这一帧的主色记进它的颜色历史。
	//
	// 只有主色占比够高、不是覆盖物颜色、而且是这一帧里独占的颜色才记。
	// 覆盖物（属性面板纸色）会同时成为好几个类的主色，独占性检查直接把
	// 它挡在外面；淡入、海面动画则每帧给每个类记一种新颜色，一段时间后
	// 轮转范围内的颜色都在历史里，画面就不再随调色板闪烁。
	std::array<int, ShopPictureMaxPalette> best_slot = {};
	std::array<uint32_t, ShopPictureMaxPalette> candidate = {};
	std::array<bool, ShopPictureMaxPalette> candidate_ok   = {};
	std::array<int, FrameScreenColors> candidate_classes   = {};
	for (auto c = 0; c < class_count; ++c) {
		auto best = 0;
		for (auto slot = 1; slot < screen_color_count; ++slot) {
			if (hist[c][slot] > hist[c][best]) {
				best = slot;
			}
		}
		best_slot[c]     = best;
		const auto seen  = class_seen[c];
		const auto share = seen > 0 ? hist[c][best] * 100 / seen : 0;
		if (hist[c][best] > 0 && share >= FrameClassTrustPercent &&
		    !overlay_color[best]) {
			candidate[c]     = screen_colors[best];
			candidate_ok[c]  = true;
			++candidate_classes[best];
		}
	}
	for (auto c = 0; c < class_count; ++c) {
		if (!candidate_ok[c] || candidate_classes[best_slot[c]] > 1) {
			continue;
		}
		auto known = false;
		for (auto k = 0; k < art.class_color_count[c]; ++k) {
			if (art.class_colors[c][k] == candidate[c]) {
				known = true;
				break;
			}
		}
		if (known) {
			continue;
		}
		const auto slot = art.class_color_next[c];
		art.class_colors[c][slot] = candidate[c];
		art.class_color_next[c] =
		        static_cast<uint8_t>((slot + 1) % FrameClassColors);
		if (art.class_color_count[c] < FrameClassColors) {
			++art.class_color_count[c];
		}
	}

	// 这一类只要有一个已知本色还留在它自己的像素里，就仍然可信。完全不
	// 可信只发生在整类都被覆盖物压住时，那时本来也没有底图可画。
	std::array<bool, ShopPictureMaxPalette> class_trusted = {};
	for (auto c = 0; c < class_count; ++c) {
		for (auto k = 0; k < art.class_color_count[c] && !class_trusted[c];
		     ++k) {
			for (auto slot = 0; slot < screen_color_count; ++slot) {
				if (screen_colors[slot] == art.class_colors[c][k] &&
				    hist[c][slot] > 0) {
					class_trusted[c] = true;
					break;
				}
			}
		}
	}
	// 高清明暗直接用高清素材本身的颜色，不再跟随实机调色板。参考图与实机
	// 是 16 色调色板的一一置换，通道之间没有线性关系；任何 gain/offset 拟合
	// 都会逐帧乱跳（实测同一画面 gain 在 0.5、1.0、0.0 之间来回），表现就是
	// 底图颜色闪烁。上面已经确认"结构对得上"，色调就不该再参与绘制。
	std::array<ChannelFit, 3> fit = {};

	// 这一格是不是仍属于参考图里它那个颜色类：颜色必须等于该类学到的本色。
	// 判据与色调无关（学到的颜色就是当前调色板里的实际颜色），换调色板、
	// 淡入都会重新学习；而覆盖物的颜色不属于任何一类，因此不会被画上高清。
	//
	// 覆盖物颜色只在"成片"出现时才停画：属性框的纸色与参考图里的一类散点
	// 同色（只差一个色阶），纸是整片画上去的，而地图上的同色散点只有一两个
	// 像素宽。若一律按颜色停画，地图上那些散点会变成成片的低清白点。
	//
	// 成片的同色横条并不都是覆盖物：左右面板上被游戏重画过的文字笔画，
	// 长度也在 8 像素以上，而黑字同时落进参考图的很多颜色类，会被判成
	// "覆盖物色"。判据再收紧一格——只要这一格的帧缓冲颜色和参考图逐像素
	// 相同（reference），说明这里就是底图本身，游戏没有盖任何东西，照底图
	// 换高清。真正的对话框纸色与底图相差一个色阶，不会命中这一条。
	const auto belongs = [&](const uint8_t cls_id, const uint32_t color,
	                         const int run, const uint32_t reference) {
		// 帧缓冲像素与参考图逐像素相同：这里就是底图本身，直接算作属于底图。
		// 这一条不依赖颜色类统计，必须放在信任检查之前——某个颜色类被覆盖物
		// 压住而暂时不可信时，逐像素都没变的底图格仍然要换高清，否则会留下
		// 一块永远补不回来的低清。稳态画面绝大多数格子也走这一条。
		if (color == reference) {
			return true;
		}
		if (cls_id >= class_count || !class_trusted[cls_id]) {
			return false;
		}
		if (run >= FrameOverlayRunLength) {
			for (auto slot = 0; slot < screen_color_count; ++slot) {
				if (overlay_color[slot] && screen_colors[slot] == color) {
					return false;
				}
			}
		}
		for (auto k = 0; k < art.class_color_count[cls_id]; ++k) {
			const auto known = art.class_colors[cls_id][k];
			int difference   = 0;
			for (auto channel = 0; channel < 3; ++channel) {
				const auto shift = channel * 8;
				const auto a =
				        static_cast<int>((color >> shift) & 0xff);
				const auto b = static_cast<int>((known >> shift) & 0xff);
				difference += a > b ? a - b : b - a;
			}
			if (difference <= ShopPictureTolerance) {
				return true;
			}
		}
		return false;
	};
	bool fit_identity = true;
	uint8_t gain_lut[3][256] = {};
	for (auto channel = 0; channel < 3; ++channel) {
		if (std::abs(fit[channel].gain - 1.0) > 0.001 ||
		    std::abs(fit[channel].offset) > 0.5) {
			fit_identity = false;
		}
		for (auto value = 0; value < 256; ++value) {
			gain_lut[channel][value] = static_cast<uint8_t>(std::clamp(
			        static_cast<int>(std::lround(
			                fit[channel].gain * value + fit[channel].offset)),
			        0, 255));
		}
	}
	const auto modulate = [&gain_lut](const uint32_t pixel) {
		const auto r = gain_lut[0][pixel & 0xff];
		const auto g = gain_lut[1][(pixel >> 8) & 0xff];
		const auto b = gain_lut[2][pixel >> 16 & 0xff];
		return (pixel & 0xff000000u) | static_cast<uint32_t>(r) |
		       (static_cast<uint32_t>(g) << 8) |
		       (static_cast<uint32_t>(b) << 16);
	};

	// 指针方框这一帧是不是压在底图本身上：方框内大部分像素都属于某个可信
	// 颜色类才算。压在立绘、面板、窗口上时颜色本来就不属于底图，逐格登记
	// 会把整块方框贴成低清（鼠标周围出现一个低清方框）。那种地方应该由
	// 对应的图层自己按它自己的参考像素精确登记箭头，这里一格都不登。
	bool pointer_over_picture = false;
	if (pointer.available) {
		const int box_left = static_cast<int>(pointer.x) - PointerDrawSlack;
		const int box_top  = static_cast<int>(pointer.y) - PointerDrawSlack;
		int inside_box     = 0;
		int map_pixels     = 0;
		for (auto dy = 0; dy < PointerDrawHeight; ++dy) {
			const int ly = box_top + dy - art.y;
			if (ly < 0 || ly >= height) {
				continue;
			}
			const auto* srow = source +
			                   static_cast<size_t>(art.y + ly) * source_width +
			                   art.x;
			const auto* cls_row =
			        art.classes.data() + static_cast<size_t>(ly) * width;
			const auto* cell_row =
			        art.cell_opaque.data() + static_cast<size_t>(ly) * width;
			for (auto dx = 0; dx < PointerDrawWidth; ++dx) {
				const int lx = box_left + dx - art.x;
				if (lx < 0 || lx >= width) {
					continue;
				}
				if (cell_row[lx] < HdScale * HdScale / 2 ||
				    window_mask[static_cast<size_t>(ly) * width + lx] != 0 ||
				    candidate_mask[static_cast<size_t>(ly) * width + lx] !=
				            0) {
					continue;
				}
				++inside_box;
				const auto color = srow[lx] & 0x00ffffffu;
				const auto reference =
				        art.low[static_cast<size_t>(ly) * width + lx] &
				        0x00ffffffu;
				int run          = 1;
				for (int i = lx - 1;
				     i >= 0 && run < FrameOverlayRunLength &&
				     (srow[i] & 0x00ffffffu) == color;
				     --i) {
					++run;
				}
				for (int i = lx + 1;
				     i < width && run < FrameOverlayRunLength &&
				     (srow[i] & 0x00ffffffu) == color;
				     ++i) {
					++run;
				}
				if (belongs(cls_row[lx], color, run, reference)) {
					++map_pixels;
				}
			}
		}
		pointer_over_picture = inside_box >= PointerDrawWidth * PointerDrawHeight / 2 &&
		                       map_pixels * 2 >= inside_box;
	}

	// 逐矩形判定：这块写入是真的压在框体上的窗口 / 菜单，还是游戏把框体
	// 同一块区域重画了一遍（换数值、刷新面板）。面板重绘与参考图几乎完全
	// 一致，菜单 / 对话框会带来大量新像素。只判一次，不逐格决定画不画，
	// 所以淡入、换调色板、另一块 graph.dat 都不会让整片面板掉回低清。
	const auto unmask_rect = [&](const int x0, const int y0, const int x1,
	                             const int y1) {
		const int cx0 = std::max(0, x0 - WindowOcclusionMargin);
		const int cy0 = std::max(0, y0 - WindowOcclusionMargin);
		const int cx1 = std::min(width, x1 + WindowOcclusionMargin);
		const int cy1 = std::min(height, y1 + WindowOcclusionMargin);
		if (cx1 <= cx0 || cy1 <= cy0) {
			return;
		}
		for (int y = cy0; y < cy1; ++y) {
			auto* row = window_mask.data() + static_cast<size_t>(y) * width;
			std::fill(row + cx0, row + cx1, static_cast<uint8_t>(0));
		}
	};
	const auto rect_is_overlay = [&](const int x0, const int y0, const int x1,
	                                 const int y1) {
		// 采样总数上界（每 2 像素一格）。用来在结论已经不可能翻转时提前收工。
		const int total_upper =
		        ((x1 - x0 + 1) / 2) * ((y1 - y0 + 1) / 2);
		int samples   = 0;
		int mismatch  = 0;
		int processed = 0;
		for (int y = y0; y < y1; y += 2) {
			const auto* srow = row_at(y);
			const auto* crow = art.cell_opaque.data() +
			                   static_cast<size_t>(y) * width;
			const auto* cls = art.classes.data() +
			                  static_cast<size_t>(y) * width;
			for (int x = x0; x < x1; x += 2) {
				++processed;
				if (crow[x] < HdScale * HdScale / 2) {
					continue;
				}
				// 指针像素不是窗口内容，参与比对会把"这是不是真窗口"判歪。
				if (pointer.inside(art.x + x, art.y + y)) {
					continue;
				}
				++samples;
				// 与逐像素绘制同一判据：这一格已经不再属于参考图的颜色类，
				// 说明它是窗口 / 对话框画上去的内容；否则只是框体被重画。
				const auto color = srow[x] & 0x00ffffffu;
				int run          = 1;
				for (int i = x - 1;
				     i >= 0 && run < FrameOverlayRunLength &&
				     (srow[i] & 0x00ffffffu) == color;
				     --i) {
					++run;
				}
				for (int i = x + 1;
				     i < width && run < FrameOverlayRunLength &&
				     (srow[i] & 0x00ffffffu) == color;
				     ++i) {
					++run;
				}
				const auto reference =
				        art.low[static_cast<size_t>(y) * width + x] &
				        0x00ffffffu;
				// 长条纯色（对话框纸面、菜单底色）只有与参考逐像素相同才算
				// 底图本身；与底图差一个色阶的纸色即使落进参考图的某个颜色
				// 类，也必须算作遮挡物。否则"与右侧主面板重叠的对话框"会被
				// 判成框体重画（occludes=0），窗口恢复整块跳过，面板高清就从
				// 对话框里透出来——这正是穿透的记账根源。
				const bool is_base =
				        color == reference ||
				        (run < FrameOverlayRunLength &&
				         belongs(cls[x], color, run, reference));
				if (!is_base) {
					++mismatch;
				}
				// 提前收工：剩余采样无论怎么分布，结论都已经定死。
				//   遮挡：失配数已超过"全部采样都算作采样"时的阈值；
				//   不遮挡：剩余采样全部失配也达不到阈值。
				if (mismatch * 100 > total_upper * WindowRectOccludePercent) {
					return true;
				}
				if (samples != 0 &&
				    (mismatch + (total_upper - processed)) * 100 <=
				            samples * WindowRectOccludePercent) {
					return false;
				}
			}
		}
		return samples != 0 &&
		       mismatch * 100 > samples * WindowRectOccludePercent;
	};

	// 复用上一帧的逐窗口判定：源帧区域、窗口集合与指针位置都没变时，
	// rect_is_overlay 的结果必然相同，整块扫描全部省掉。
	bool reuse_overlay = false;
	if (overlay_signature_valid &&
	    overlay_signature_art == art.low.data() &&
	    overlay_signature_pointer ==
	            (pointer.available
	                     ? (static_cast<uint32_t>(pointer.x) << 16) |
	                               pointer.y
	                     : 0xffffffffu) &&
	    overlay_signature_windows == window_set_hash() &&
	    overlay_signature_pixels.size() ==
	            static_cast<size_t>(width) * height) {
		reuse_overlay = true;
		for (int y = 0; y < height && reuse_overlay; ++y) {
			const auto* srow = row_at(y);
			const auto* prow =
			        overlay_signature_pixels.data() +
			        static_cast<size_t>(y) * width;
			if (std::memcmp(srow, prow,
			                static_cast<size_t>(width) * sizeof(uint32_t)) !=
			    0) {
				reuse_overlay = false;
			}
		}
	}

	window_occludes_valid = true;
	window_occludes.fill(0);
	int rect_kept    = 0;
	int rect_skipped = 0;
	for (size_t i = 0; i < window_rect_count; ++i) {
		auto& window = window_rects[i];
		if (window.lost_frames != 0 ||
		    (frame_base_known && window.batch < frame_base_batch)) {
			continue;
		}
		const int x0 = std::max(0, window.x - art.x);
		const int y0 = std::max(0, window.y - art.y);
		const int x1 = std::min(width, window.x - art.x + window.width);
		const int y1 = std::min(height, window.y - art.y + window.height);
		if (x1 <= x0 || y1 <= y0) {
			continue;
		}
		if (reuse_overlay ? (window.occlude_last != 0)
		                  : false) {
			window.occlude_last = 1;
			window_occludes[i] = 1;
			++rect_kept;
			continue;
		}
		if (!reuse_overlay) {
			// 逐行带判定，而不是整块一刀切：对话框展开 / 收起时，写入矩形
			// 已经覆盖整块，但画面里只有一部分真的被面板盖住。整块一律停画
			// 会让还没盖到的地方提前掉回 4 倍原始像素；按带判定则只停那些
			// 确实被盖住的带。
			bool any_overlay = false;
			for (int by = y0; by < y1; by += WindowBandHeight) {
				const int by1 = std::min(y1, by + WindowBandHeight);
				if (rect_is_overlay(x0, by, x1, by1)) {
					any_overlay = true;
				} else {
					unmask_rect(x0, by, x1, by1);
					++rect_skipped;
				}
			}
			if (any_overlay) {
				window.occlude_last = 1;
				window_occludes[i] = 1;
				++rect_kept;
				continue;
			}
		}
		window.occlude_last = 0;
		// 其实只是框体自己被重画了那一片：不遮挡，高清照画。
		unmask_rect(x0, y0, x1, y1);
		++rect_skipped;
		if (composite_count % 60 == 0) {
		}
	}
	for (auto& candidate : window_candidates) {
		if (!candidate.used ||
		    (frame_base_known && candidate.batch < frame_base_batch)) {
			continue;
		}
		const int cw = candidate.x1 - candidate.x0 + 1;
		const int ch = candidate.y1 - candidate.y0 + 1;
		if (cw * 100 >= VgaWidth * WindowMaxScreenPercent &&
		    ch * 100 >= VgaHeight * WindowMaxScreenPercent) {
			continue;
		}
		const int x0 = std::max(0, candidate.x0 - art.x);
		const int y0 = std::max(0, candidate.y0 - art.y);
		const int x1 = std::min(width, candidate.x1 + 1 - art.x);
		const int y1 = std::min(height, candidate.y1 + 1 - art.y);
		if (x1 <= x0 || y1 <= y0) {
			continue;
		}
		const bool is_overlay = reuse_overlay
		                                ? (candidate.occlude_last != 0)
		                                : false;
		candidate.occlude_last = is_overlay ? 1 : 0;
		if (reuse_overlay) {
			if (!is_overlay) {
				unmask_rect(x0, y0, x1, y1);
			}
			continue;
		}
		bool any_overlay = false;
		for (int by = y0; by < y1; by += WindowBandHeight) {
			const int by1 = std::min(y1, by + WindowBandHeight);
			if (rect_is_overlay(x0, by, x1, by1)) {
				any_overlay = true;
			} else {
				unmask_rect(x0, by, x1, by1);
			}
		}
		candidate.occlude_last = any_overlay ? 1 : 0;
	}

	// 本帧重新判过了：把这张底图的源像素与窗口集合记下来，下一帧若完全
	// 没变就直接复用上面的结论。
	if (!reuse_overlay) {
		overlay_signature_pixels.resize(
		        static_cast<size_t>(width) * height);
		for (int y = 0; y < height; ++y) {
			std::memcpy(overlay_signature_pixels.data() +
			                    static_cast<size_t>(y) * width,
			            row_at(y),
			            static_cast<size_t>(width) * sizeof(uint32_t));
		}
		overlay_signature_art     = art.low.data();
		overlay_signature_windows = window_set_hash();
		overlay_signature_pointer =
		        pointer.available
		                ? (static_cast<uint32_t>(pointer.x) << 16) | pointer.y
		                : 0xffffffffu;
		overlay_signature_valid = true;
	}

	// 六个角色头像的装饰外框（含右、下阴影）是底图 graph2 自带的一部分。
	// 点击头像时游戏会用高亮色把这一圈重画一遍（按下与弹起是两种样子），
	// 颜色一时不属于任何可信颜色类，整圈就会掉回 4 倍低清。这里把这一圈
	// 认作底图：只要这格没被窗口压住、颜色也不是覆盖物纸色，就照底图换
	// 高清。不能因为头像内部被改画（按下高亮、换表情）就整圈放弃——外框
	// 本来就不属于头像本体，内部怎么变都不影响它。
	const auto is_overlay_color = [&](const uint32_t color) {
		for (auto slot = 0; slot < screen_color_count; ++slot) {
			if (screen_colors[slot] == color && overlay_color[slot]) {
				return true;
			}
		}
		return false;
	};
	// 资料框是否在屏上：数框体矩形里成片的覆盖物纸色。开合动画的每一帧都
	// 至少留着一块纸面，而资料框立绘可能没被重画、六固定选框也还没被完全
	// 盖住；只看"立绘这一帧画没画"会因为帧数超时而闪。
	int profile_dialog_paper_cells = 0;
	// 这一帧纸面实际占住的范围（屏幕坐标）。开合动画期间纸面比整个矩形小，
	// 恢复范围要跟着它走，否则还没被纸面盖住的底图会先退回原始像素。
	int paper_x0 = VgaWidth;
	int paper_y0 = VgaHeight;
	int paper_x1 = 0;
	int paper_y1 = 0;
	if (portrait_scene_active) {
		// sy 是底图坐标（内容区从 40 起），屏幕坐标 = sy + ContentYOffset。
		for (int sy = ProfileDialogTop - ContentYOffset;
		     sy < ProfileDialogBottom - ContentYOffset; sy += 2) {
			const auto* prow = row_at(sy);
			const auto* lrow =
			        art.low.data() + static_cast<size_t>(sy) * width;
			int sx = ProfileDialogLeft;
			// 本行纸带跨过的范围：整行纸色足够长才算纸面，底图里的同色
			// 大片（墙、海面）不会因为在框体矩形里就整行标成纸面。
			int row_cells = 0;
			int row_x0    = VgaWidth;
			int row_x1    = 0;
			// 本行里已被确认为纸面的连续段。只标记这些段，不再整行填充：
			// 展开动画中纸带常常被立绘或地图断开，整行 fill 会把断口里的地图
			// 也标成纸面，那些格子于是不登记底图高清，恢复阶段也不碰它们，
			// 就在框体边缘留下一条位置固定、掉回 4 倍原像素的横带。
			std::array<std::pair<int, int>, 32> row_segments = {};
			size_t row_segment_count = 0;
			while (sx < ProfileDialogRight) {
				const auto color = prow[sx] & 0x00ffffffu;
				auto end         = sx + 1;
				while (end < ProfileDialogRight &&
				       (prow[end] & 0x00ffffffu) == color) {
					++end;
				}
				// 纸色是成片的大块；底图里的同色散点只有一两像素宽，而且
				// 与参考底图不同才算"游戏后画的覆盖物"。
				if (end - sx >= 8 && is_overlay_color(color) &&
				    color != (lrow[sx] & 0x00ffffffu)) {
					profile_dialog_paper_cells += (end - sx + 1) / 2;
					row_cells += (end - sx + 1) / 2;
					row_x0 = std::min(row_x0, sx);
					row_x1 = std::max(row_x1, end);
					paper_x0 = std::min(paper_x0, sx);
					paper_x1 = std::max(paper_x1, end);
					paper_y0 = std::min(paper_y0, sy);
					paper_y1 = std::max(paper_y1, sy + 2);
					if (row_segment_count < row_segments.size()) {
						row_segments[row_segment_count++] = {sx, end};
					}
				}
				sx = end;
			}
			// 逐格标记这一行（扫描步长 2，两行都要标）。门槛 12 格：
			// 展开动画里每条纸带都是整行宽，底图里的同色小块远达不到。
			if (row_cells >= 12 && row_x1 > row_x0 &&
			    profile_paper_mask.size() ==
			            static_cast<size_t>(VgaWidth) * VgaHeight) {
				for (int my = sy; my < sy + 2; ++my) {
					const int screen_y = my + ContentYOffset;
					if (screen_y < 0 || screen_y >= VgaHeight) {
						continue;
					}
					auto* mrow = profile_paper_mask.data() +
					             static_cast<size_t>(screen_y) * VgaWidth;
					for (size_t s = 0; s < row_segment_count; ++s) {
						std::fill(mrow + row_segments[s].first,
						          mrow + row_segments[s].second,
						          static_cast<uint8_t>(1));
					}
				}
			}
		}
	}
	profile_dialog_paper_on_screen = profile_dialog_paper_cells >= 300;
	if (profile_dialog_paper_on_screen) {
		profile_dialog_paint_frame = composite_count;
		profile_paper_frame = composite_count;
		profile_paper_left = std::max(ProfileDialogLeft, paper_x0);
		profile_paper_top =
		        std::max(ProfileDialogTop, paper_y0 + ContentYOffset);
		profile_paper_right = std::min(ProfileDialogRight, paper_x1);
		profile_paper_bottom =
		        std::min(ProfileDialogBottom, paper_y1 + ContentYOffset);
		profile_paper_rect_valid = profile_paper_right > profile_paper_left &&
		                           profile_paper_bottom > profile_paper_top;
	} else {
		// 纸面刚消失的几帧继续按最后一帧的纸面处理：收起动画的尾巴不能被
		// 误当成"框体不在了"，否则那一块会露出底图高清。
		profile_paper_rect_valid =
		        profile_paper_frame != 0 &&
		        composite_count - profile_paper_frame <= 6;
	}
	if (profile_paper_rect_valid) {
		if (profile_paper_left != profile_paper_prev_left ||
		    profile_paper_top != profile_paper_prev_top ||
		    profile_paper_right != profile_paper_prev_right ||
		    profile_paper_bottom != profile_paper_prev_bottom) {
			profile_paper_prev_left    = profile_paper_left;
			profile_paper_prev_top     = profile_paper_top;
			profile_paper_prev_right   = profile_paper_right;
			profile_paper_prev_bottom  = profile_paper_bottom;
			profile_paper_moved_frame  = composite_count;
		}
	}

	constexpr int PortraitFrameSlack = 2;
	std::array<const DrawCommand*, ScenePortraitBoxes.size()> portrait_frames = {};
	for (const auto& command : draw_commands) {
		for (size_t i = 0; i < ScenePortraitBoxes.size(); ++i) {
			if (command.x == ScenePortraitBoxes[i].first &&
			    command.y == ScenePortraitBoxes[i].second) {
				portrait_frames[i] = &command;
			}
		}
	}
	std::array<bool, ScenePortraitBoxes.size()> portrait_frame_paintable = {};
	for (size_t i = 0; i < portrait_frames.size(); ++i) {
		const auto* command = portrait_frames[i];
		portrait_frame_paintable[i] = command != nullptr && command->matched_last;
	}
	const auto in_portrait_frame_ring = [&](const int sx, const int sy) {
		// 资料框开着时，压在框体上的装饰外框不能再按底图铺高清，否则会直接
		// 盖在资料框纸面上（窗口跟踪漏登记的帧尤其明显）。开合动画阶段纸面
		// 还在，也必须算"开着"。
		if ((profile_dialog_open() || profile_dialog_paper_on_screen) &&
		    inside_profile_dialog(sx, sy)) {
			return false;
		}
		for (size_t i = 0; i < portrait_frames.size(); ++i) {
			if (!portrait_frame_paintable[i]) {
				continue;
			}
			const auto* command = portrait_frames[i];
			const int px        = static_cast<int>(command->x);
			const int py        = static_cast<int>(command->y) + ContentYOffset;
			const int left      = px - PortraitFrameLeft - PortraitFrameSlack;
			const int top       = py - PortraitFrameTop - PortraitFrameSlack;
			const int right =
			        px + Kao64Width + PortraitFrameRight + PortraitFrameSlack;
			const int bottom =
			        py + Kao64Height + PortraitFrameBottom + PortraitFrameSlack;
			if (sx < left || sx >= right || sy < top || sy >= bottom) {
				continue;
			}
			// 头像本体由立绘层负责，这里只管外圈边框。
			if (sx >= px && sx < px + Kao64Width && sy >= py &&
			    sy < py + Kao64Height) {
				continue;
			}
			return true;
		}
		return false;
	};
	// 六固定头像框本体：这一块由第2层的高清立绘负责覆盖。只要该框此刻确实
	// 还显示着立绘（matched_last 且场景仍在头像选择态），第1层就不必逐格做
	// 颜色类判定——直接照底图换高清，立绘随后盖在上面。素材若有透明像素，
	// 底图正好从下面露出来，不会留下低清空洞。
	const auto in_painted_portrait_body = [&](const int sx, const int sy) {
		if (!portrait_scene_active) {
			return false;
		}
		for (size_t i = 0; i < portrait_frames.size(); ++i) {
			const auto* command = portrait_frames[i];
			if (command == nullptr || !command->matched_last) {
				continue;
			}
			const int px = static_cast<int>(command->x);
			const int py = static_cast<int>(command->y) + ContentYOffset;
			if (sx >= px && sx < px + Kao64Width && sy >= py &&
			    sy < py + Kao64Height) {
				// 立绘层会跳过被指针 / 对话框 / 面板盖住的像素（covered）。
				// 这些像素第1层不能顺手铺底图：立绘不会覆盖它们，露出来的
				// 就是高清底图，而不是游戏自己画的指针或面板。
				const auto lx = sx - px;
				const auto ly = sy - py;
				if (command->covered[static_cast<size_t>(ly) * Kao64Width + lx] !=
				    0) {
					return false;
				}
				return true;
			}
		}
		return false;
	};
	// 第二遍：矩形遮挡先定完，然后两道判定——逐格守卫与素材 alpha。
	// 逐格守卫是安全网：游戏在底图之后画的东西只要没被写追踪登记成窗口，
	// 矩形这一层就看不见它，但它和"参考图按当前亮度变换后的预测色"必然
	// 对不上。这一层与窗口登记是否完整无关，所以头像框、人物属性面板这类
	// 漏登记的界面不会在任何场景、任何阶段被底图高清盖住。
	//
	const int high_stride = width * HdScale;
	// 资料框纸面：候选矩形不再否决底图记账之后，纸面这一块仍然必须否决，
	// 否则底图高清会从纸面里透出来。否决用本帧的逐格纸面掩码，不用包围盒：
	// 开合动画是一帧画 / 擦一条横带，包围盒会把夹在两条纸带之间、已经露出
	// 底图的格子也算成纸面，那一块就会被写回 4 倍原像素。掩码只覆盖本帧真正
	// 被纸带盖住的格子，纸带一离开，底图记账立刻恢复。
	const bool have_paper_mask =
	        profile_paper_mask.size() ==
	        static_cast<size_t>(VgaWidth) * VgaHeight;
	// 诊断插桩（仅 trace 开启时输出）：把"第1层跳过、保持游戏低清"的像素
	// 按 16x16 块聚合定位露出的低清区域；每块同时记 in_window / belongs 命中
	// 数，用于判断是 candidate_mask 缺失（win 低）还是参考图对不上（bel 低）。
	// 逐像素的 belongs 失败样本另存 BELFAIL 环，供离线复算判定。
	constexpr int LowResBlockW = VgaWidth / 16;
	constexpr int LowResBlockH = VgaHeight / 16;
	std::array<uint16_t, LowResBlockW * LowResBlockH> lowres_fall = {};
	std::array<uint16_t, LowResBlockW * LowResBlockH> lowres_win  = {};
	std::array<uint16_t, LowResBlockW * LowResBlockH> lowres_bel  = {};
	std::array<uint16_t, LowResBlockW * LowResBlockH> lowres_tr   = {};
	struct LowResFailSample {
		int sx = 0;
		int sy = 0;
		int cls = 0;
		uint32_t color = 0;
		uint32_t ref   = 0;
		uint16_t run   = 0;
	};
	static constexpr int LowResFailCap = 64;
	std::array<LowResFailSample, LowResFailCap> lowres_fails = {};
	int lowres_fail_count = 0;
	// 诊断门控：港口非建筑帧照旧；建筑期仅在 dirty 帧（转场重画）打开，
	// 照亮"退出建筑转场期面板区 fall 分布"盲区（诊断构建，定案后回收）。
	// dirty 判定用帧级快照 frame_writes_seen：vga_write_dirty 在
	// window_update 里已被清掉。
	const bool lowres_diag  = art.masked && sea2_scene == Sea2Scene::Port &&
	                          (!scene_in_building || frame_writes_seen);
	// PANELDIAG 诊断（定案后回收）：建筑期 dirty 帧，port 框对面板矩形
	// （x484–639 y111–334，按 port.png 实测）分保高清掩码内/外统计 fall，
	// 量化退出转场残留的"核心 vs 暴露带"分布。
	const bool panel_diag =
	        lowres_diag && art.folder == "FRAMES" && art.name == "port" &&
	        scene_in_building;
	int panel_diag_in_mask  = 0;
	int panel_diag_out_mask = 0;
	for (int y = 0; y < height; ++y) {
		const auto* crow = art.cell_opaque.data() +
		                   static_cast<size_t>(y) * width;
		const auto* hrow = art.high.data() +
		                   static_cast<size_t>(y * HdScale) * high_stride;
		const auto* srow = row_at(y);
		const auto* lrow = art.low.data() + static_cast<size_t>(y) * width;
		const auto* cls  = art.classes.data() + static_cast<size_t>(y) * width;
		// 关系位判定用：底图换调色板、整体偏色时"是否等于右邻 / 下邻"的模式
		// 不变，而覆盖物会带来新结构。是/否框外环带用它替代颜色统计判归属。
		const auto* srow_below = (y + 1 < height) ? row_at(y + 1) : nullptr;
		const auto* lrow_below =
		        (y + 1 < height)
		                ? art.low.data() + static_cast<size_t>(y + 1) * width
		                : nullptr;
		const auto base_relation_matches = [&](const int lx) {
			const auto here     = srow[lx] & 0x00ffffffu;
			const auto ref_here = lrow[lx] & 0x00ffffffu;
			bool here_right     = true;
			bool ref_right      = true;
			bool here_down      = true;
			bool ref_down       = true;
			if (lx + 1 < width) {
				here_right = here == (srow[lx + 1] & 0x00ffffffu);
				ref_right  = ref_here == (lrow[lx + 1] & 0x00ffffffu);
			}
			if (srow_below != nullptr && lrow_below != nullptr) {
				here_down = here == (srow_below[lx] & 0x00ffffffu);
				ref_down  = ref_here == (lrow_below[lx] & 0x00ffffffu);
			}
			return here_right == ref_right && here_down == ref_down;
		};
		// 本行同色连续长度：覆盖物纸色是成片的大块，底图里的同色散点只有
		// 一两个像素宽，靠它区分"这片纸"和"地图上的白点"。
		std::array<uint16_t, VgaWidth> run_row = {};
		for (int x = 0; x < width;) {
			const auto color = srow[x] & 0x00ffffffu;
			auto end         = x + 1;
			while (end < width && (srow[end] & 0x00ffffffu) == color) {
				++end;
			}
			const auto len = static_cast<uint16_t>(end - x);
			for (auto i = x; i < end; ++i) {
				run_row[i] = len;
			}
			x = end;
		}
		auto* drow = destination +
		             static_cast<size_t>(art.y + y) * HdScale *
		                     destination_stride +
		             art.x * HdScale;
		for (int x = 0; x < width; ++x) {
			const auto index = static_cast<size_t>(y) * width + x;
			const int sx = art.x + x;
			const int sy = art.y + y;
			// 退出建筑转场（内景 miss 期间）：游戏正重画菜单露出的底图，参考
			// 匹配短暂失配，下面会把这一格当覆盖物保持低清。保高清掩码矩形内
			// 此时无条件视同窗口，直接画高清，盖过失配窗口；透明格仍在下方
			// 先行跳过，指针登记与底图记账不受影响。
			const bool exit_hd_force =
			        scene_exit_hd_force_frame == sea2_hd_frame_index &&
			        keep_mask_active_at(sx, sy);
			const bool in_window = window_mask[index] != 0 ||
			                       candidate_mask[index] != 0 ||
			                       exit_hd_force;
			// 只有"已经登记成窗口"的矩形才禁止记账成底图；候选不算。
			const bool in_registered_window = window_mask[index] != 0;
			// 诊断块索引：16x16 屏幕像素一格；只在港口整屏诊断时计算。
			const int blk =
			    lowres_diag && sx >= 0 && sx < VgaWidth && sy >= 0 &&
			        sy < VgaHeight
			        ? (sy / 16) * LowResBlockW + sx / 16
			        : -1;
			if (blk >= 0 && in_window) {
				++lowres_win[blk];
			}
			if (crow[x] < HdScale * HdScale / 2) {
				if (blk >= 0) {
					++lowres_tr[blk];
				}
				continue;  // 素材本身透明的格子
			}
			// 第3/4层占位格：上层会整块盖掉，这里不做任何归属判定，
			// 直接铺高清底图。这是“减少相互遮挡计算量”的主要收益点。
			const bool claimed = !claim_mask.empty() && claim_mask[index] != 0;
			if (!claimed) {
				// 底层高清照画：窗口矩形只是"游戏写过这块显存"的粗略包围盒，
				// 矩形里往往大半仍是没被改动的底图（面板只占其中一部分）。
				// 第1层完全不看覆盖关系：窗口内也照画高清，谁盖住谁由第2层
				// window_restore_pixels() 决定。逐格守卫只用来挡住底图之外
				// 的杂物（指针等），不再拿它决定窗口区域画不画。
				// 已画出高清立绘的六固定头像框本体由第2层覆盖：第1层在这里不再
				// 做逐格颜色类判定，直接照底图换高清（立绘随后盖在上面）。
				if (!in_painted_portrait_body(sx, sy)) {
					// 这一格是不是底图本身。第1层无论是否在窗口里都算一次，
					// 结果记进 frame_map_keep：第2层恢复窗口像素时据此保留
					// 高清，不再因为海面波动、调色板轮转把底图误判成窗口内容。
					const bool map_belongs =
					        belongs(cls[x], srow[x] & 0x00ffffffu,
					                run_row[x], lrow[x] & 0x00ffffffu);
					if (blk >= 0 && map_belongs) {
						++lowres_bel[blk];
					}
					// 窗口内的像素一律不登记：窗口是游戏自己画上去的内容，谁盖住
					// 谁由第2层 window_restore_pixels() 决定。对话框纸色、菜单底色
					// 常常正好等于底图的某个颜色类，若在这里登记成"底图本身"，
					// 第1层的右侧主面板就会从对话框里透出来（穿透）。窗口内与参考
					// 逐像素相同的格子本来就由 window_restore 的相等判定保留高清，
					// 不需要这里再标一次。
					const bool in_profile_dialog =
					        have_paper_mask && sx >= 0 && sx < VgaWidth &&
					        sy >= 0 && sy < VgaHeight &&
					        profile_paper_mask[static_cast<size_t>(sy) * VgaWidth +
					                           sx] != 0;
					if (map_belongs && !in_registered_window &&
					    !in_profile_dialog && sx >= 0 &&
					    sx < VgaWidth && sy >= 0 && sy < VgaHeight) {
						frame_map_keep[static_cast<size_t>(sy) * VgaWidth +
						               sx] = 1;
						// 港口整屏框体：整屏恢复模式下第2层忽略 frame_map_keep
						// （见 window_restore_pixels），面板重绘像素严格不等于
						// 一次性自举参考图就会被写回低清、盖掉第1层高清——退出
						// 建筑后的残留。内景美术同情形靠 frame_hd_art 保护
						// （见 draw_scene_picture），框体此前漏登记。这里并行
						// 登记：hd_art 判定线对强制区像素同样生效，条件已排除
						// 注册窗口与对话框纸面，菜单不受影响。
						// 建筑内同样登记：会话框收起时游戏会把港口整屏批量写回，
						// 旧窗口尚在、vga_write_accum 覆盖右面板，force_low 的
						// marker 1 会让 forced 跳过 same_reference/map_keep，只有
						// frame_hd_art 能在强制写回之后保住第1层画好的高清面板
						// 标签（数值格 belongs 不成立，仍按原流程走数字管线）。
						if (sea2_scene == Sea2Scene::Port) {
							frame_hd_art[static_cast<size_t>(sy) *
							             VgaWidth +
							             sx] = 1;
						}
					}
					// 指针只在此登记候选像素，不参与本函数的遮挡与叠加判定，
					// 合成最后统一由 draw_pointer_overlay() 覆盖到最上层。
					// 判据是"这一格的颜色已经不是它那个参考颜色类的本色"：实机与
					// 参考图的调色板是整体置换的，按参考色逐像素比 RGB 会几乎全中，
					// 把整个指针方框都登记成低清（箭头周围一圈低清像素）。逐类比对
					// 本色则只留下真正不属于底图的像素，也就是箭头本体。
					if (pointer_over_picture && pointer.inside_draw(sx, sy) &&
					    !map_belongs) {
						note_pointer_pixel(sx, sy);
					}
					// 结构判定：这一格是否仍属于参考图里它那个颜色类。指针、
					// 杂物不属于任何可信类，保持游戏原样；窗口区域不在此列，
					// 第1层照画高清，覆盖交给第2层。判据与色调无关，换调色板、
					// 淡入、整体偏色都不会误判。
					if (!in_window && !map_belongs) {
						const auto color = srow[x] & 0x00ffffffu;
						// 是/否框外环带：框自身的颜色同时落进很多参考颜色类，会被
						// 判成"覆盖物色"，框外同色的底图元素于是跟着被判掉，表现
						// 就是开框时周边一圈掉高清。这一圈是已知第4层覆盖物的邻域，
						// 改用与调色板无关的关系位判定：本帧像素与参考图在"是否等于
						// 右邻 / 下邻"上一致，就说明它仍是底图，照常换高清。
						// 资料框外框范围要排除：纸面 / 装饰外框是均匀色覆盖物，关系
						// 位恒为（等于右邻、等于下邻），参考底图同关系位像素过半，
						// 关系位判据会把一半以上的覆盖物像素放行，把高清底图画到资料
						// 框上并经 frame_map_keep 保留到屏幕，表现为是/否框周边一圈
						// 穿透（2026-12-21 修复）。
						const bool ring_base =
						        sea2_yesno_ring_pixel(sx, sy) &&
						        !inside_profile_outer_frame(sx, sy) &&
						        base_relation_matches(x);
						if (ring_base && sx >= 0 && sx < VgaWidth && sy >= 0 &&
						    sy < VgaHeight) {
							// 判定成底图就要登记给第2层：窗口 / 累积写入的包围盒
							// 恢复范围覆盖这一圈，少了这一位高清会被写回 4 倍。
							frame_map_keep[static_cast<size_t>(sy) * VgaWidth +
							               sx] = 1;
						}
						// 头像装饰外框是底图的一部分：点击时被高亮色重画会导致
						// 颜色一时对不上，这里仍按底图换高清，避免整圈短暂掉低清。
						if (!ring_base &&
						    !(in_portrait_frame_ring(sx, sy) &&
						      !is_overlay_color(color))) {
							// 诊断：这一格保持游戏低清像素。记块计数，并抽样
							// 保存 belongs 判定输入，供离线复算为什么没通过。
							// 指针像素必然不属于底图，不占样本名额。
							if (blk >= 0) {
								++lowres_fall[blk];
								// PANELDIAG（定案后回收）：面板矩形内 fall 的
								// 掩码内/外分布，量化退出转场残留的"核心 vs
								// 暴露带"。
								if (panel_diag && sx >= 484 && sx <= 639 &&
								    sy >= 111 && sy <= 334) {
									if (keep_mask_active_at(sx, sy)) {
										++panel_diag_in_mask;
									} else {
										++panel_diag_out_mask;
									}
								}
								const bool fail_is_pointer =
								        pointer_over_picture &&
								        pointer.inside_draw(sx, sy);
								if (!fail_is_pointer &&
								    lowres_fail_count < LowResFailCap) {
									lowres_fails[lowres_fail_count++] = {
									    sx,
									    sy,
									    static_cast<int>(cls[x]),
									    color,
									    lrow[x] & 0x00ffffffu,
									    run_row[x]};
								}
							}
							continue;
						}
					}
				}
			}
			const auto* tile = hrow + x * HdScale;
			auto* block      = drow + x * HdScale;
			for (int dy = 0; dy < HdScale; ++dy) {
				const auto* src =
				        tile + static_cast<size_t>(dy) * high_stride;
				auto* out = block + static_cast<size_t>(dy) * destination_stride;
				for (int dx = 0; dx < HdScale; ++dx) {
					if ((src[dx] >> 24) >= 128) {
						out[dx] = fit_identity
						                  ? (src[dx] & 0x00ffffffu)
						                  : modulate(src[dx]);
					}
				}
			}
		}
	}
	// 诊断输出：低清块分布（16x16 块，坐标是屏幕像素原点）+ 每块门控命中
	// 计数。fall>0 的块才会打印；win 高 fall 高说明候选/窗口在场仍掉低清
	// （被上层覆写），win=0 fall 高说明 mask 缺席且 belongs 失败（参考图
	// 对不上重画像素）。BELFAIL 给失败像素的完整判定输入。
	if (lowres_diag) {
		int total_fall = 0;
		int total_win  = 0;
		int total_bel  = 0;
		int total_tr   = 0;
		for (auto i = 0; i < LowResBlockW * LowResBlockH; ++i) {
			total_fall += lowres_fall[i];
			total_win  += lowres_win[i];
			total_bel  += lowres_bel[i];
			total_tr   += lowres_tr[i];
		}
		sea2_trace_event("LOWRES total fall=%d win=%d bel=%d tr=%d fails=%d",
		                 total_fall, total_win, total_bel, total_tr,
		                 lowres_fail_count);
		int blocks_printed = 0;
		int blocks_total   = 0;
		for (auto by = 0; by < LowResBlockH; ++by) {
			for (auto bx = 0; bx < LowResBlockW; ++bx) {
				const auto i = by * LowResBlockW + bx;
				if (lowres_fall[i] == 0) {
					continue;
				}
				++blocks_total;
				if (blocks_printed >= 64) {
					continue;
				}
				++blocks_printed;
				sea2_trace_event(
				    "LOWRESB %d,%d fall=%u win=%u bel=%u tr=%u",
				    bx * 16, by * 16,
				    static_cast<unsigned>(lowres_fall[i]),
				    static_cast<unsigned>(lowres_win[i]),
				    static_cast<unsigned>(lowres_bel[i]),
				    static_cast<unsigned>(lowres_tr[i]));
			}
		}
		if (blocks_total > blocks_printed) {
			sea2_trace_event("LOWRES blocks_truncated=%d/%d",
			                 blocks_printed, blocks_total);
		}
		for (auto i = 0; i < lowres_fail_count; ++i) {
			const auto& f = lowres_fails[i];
			sea2_trace_event(
			    "BELFAIL %d,%d cls=%d scr=%06x ref=%06x run=%u",
			    f.sx, f.sy, f.cls,
			    static_cast<unsigned>(f.color),
			    static_cast<unsigned>(f.ref),
			    static_cast<unsigned>(f.run));
		}
		if (panel_diag) {
			sea2_trace_event("PANELDIAG in=%d out=%d",
			                 panel_diag_in_mask, panel_diag_out_mask);
		}
	}
}

// ---------------------------------------------------------------
// 舰船立绘（船只信息面板 / 造船厂购船面板）
//
// 船图同样不是能从资源里直接取到的位图，处理方式与内景小画一致：运行时把
// 固定矩形里的低清参考与当前帧逐像素比对，只有确实还是这张图的位置才换成
// 4 倍高清版本。指针、光标或其他重绘盖住的小块会自然保留游戏原样。
//
// 目录约定：
#pragma endregion

// ============================================================================
// 模块 9 · 船图与主菜单 / 新游戏
// 船图载入与槽位绘制、主菜单文字匹配、新游戏/港口/海面底图绘制。
// ============================================================================
#pragma region Module 9 - Ships, main menu and new game
//   assets/original/SHIPS/<名字>.png   游戏原始分辨率 128x96
//   assets/hd/SHIPS/<名字>.png         4 倍 512x384，可带 alpha（alpha 低于
//                                      50% 的像素不替换）
// ---------------------------------------------------------------
namespace {

constexpr int ShipPictureWidth     = 128;
constexpr int ShipPictureHeight    = 96;
constexpr int ShipPictureTolerance = 12;
// 整块里至少这么多像素仍与参考图一致才算命中。指针只会盖住很小一块，不同
// 船种的图差异远大于这个比例。
constexpr int ShipPictureMinMatchPercent = 85;

struct ShipSlot {
	int x;
	int y;
};

// 只用实测过的两个位置：船只信息面板与造船厂购船面板，均为 128x96。
constexpr ShipSlot ShipSlots[] = {
        {136, 88},   // 船只信息面板
        {120, 200},  // 造船厂购船面板
};

struct ShipArt {
	std::string name   = {};
	bool usable        = false;
	std::vector<uint32_t> low  = {};
	std::vector<uint32_t> high = {};
};

std::vector<ShipArt> ship_arts       = {};
bool ship_arts_attempted             = false;

// 读成 0xAARRGGBB，用于可能带 alpha 的高清图。
bool load_ship_png_rgba(const std::string& path, const int width,
                        const int height, std::vector<uint32_t>& pixels)
{
	auto* loaded = IMG_Load(path.c_str());
	if (!loaded) {
		return false;
	}
	auto* converted = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
	SDL_FreeSurface(loaded);
	if (!converted || converted->w != width || converted->h != height ||
	    SDL_LockSurface(converted) != 0) {
		if (converted) {
			SDL_FreeSurface(converted);
		}
		return false;
	}
	pixels.resize(static_cast<size_t>(width) * height);
	for (int y = 0; y < height; ++y) {
		const auto* row = static_cast<const uint8_t*>(converted->pixels) +
		                  static_cast<size_t>(y) * converted->pitch;
		auto* out = pixels.data() + static_cast<size_t>(y) * width;
		for (int x = 0; x < width; ++x) {
			out[x] = (static_cast<uint32_t>(row[x * 4 + 3]) << 24) |
			         (static_cast<uint32_t>(row[x * 4 + 0]) << 16) |
			         (static_cast<uint32_t>(row[x * 4 + 1]) << 8) |
			         static_cast<uint32_t>(row[x * 4 + 2]);
		}
	}
	SDL_UnlockSurface(converted);
	SDL_FreeSurface(converted);
	return true;
}

void preload_ship_arts()
{
	if (ship_arts_attempted) {
		return;
	}
	ship_arts_attempted = true;

	const auto dir = assets_original_root / "SHIPS";
	std::error_code error;
	if (!std::filesystem::is_directory(dir, error)) {
		return;
	}

	std::vector<std::string> names = {};
	for (const auto& file : std::filesystem::directory_iterator(dir, error)) {
		names.push_back(file.path().filename().string());
	}
	if (error) {
		return;
	}
	std::sort(names.begin(), names.end());

	constexpr const char* PngSuffix = ".png";
	constexpr size_t PngSuffixLen   = 4;
	std::vector<std::string> seen   = {};
	for (const auto& name : names) {
		if (name.size() <= PngSuffixLen ||
		    name.compare(name.size() - PngSuffixLen, PngSuffixLen, PngSuffix) != 0) {
			continue;
		}
		ShipArt art = {};
		art.name = name.substr(0, name.size() - PngSuffixLen);
		if (std::find(seen.begin(), seen.end(), art.name) != seen.end()) {
			continue;
		}
		const auto low_path  = (dir / name).string();
		const auto high_path = (assets_root / "SHIPS" / name).string();
		if (!std::filesystem::is_regular_file(high_path)) {
			continue;
		}
		if (!load_shop_png(low_path, ShipPictureWidth, ShipPictureHeight,
		                   art.low) ||
		    !load_ship_png_rgba(high_path, ShipPictureWidth * HdScale,
		                        ShipPictureHeight * HdScale, art.high)) {
			LOG_WARNING("SEA2HD: Ship picture %s is missing or unusable",
			            art.name.c_str());
			continue;
		}
		art.usable = true;
		LOG_MSG("SEA2HD: Loaded ship picture %s", art.name.c_str());
		seen.push_back(art.name);
		ship_arts.push_back(std::move(art));
	}
}

void draw_ship_at_slot(const ShipArt& art, const ShipSlot& slot,
                       const uint32_t* source, const int source_width,
                       uint32_t* destination, const int destination_stride)
{
	if (!art.usable || slot.x + ShipPictureWidth > source_width) {
		return;
	}
	const auto* sbase = source +
	                   static_cast<size_t>(slot.y) * source_width + slot.x;

	const auto differs = [](const uint32_t a, const uint32_t b) {
		int difference = 0;
		for (auto channel = 0; channel < 3; ++channel) {
			const auto shift = channel * 8;
			const auto va    = static_cast<int>((a >> shift) & 0xff);
			const auto vb    = static_cast<int>((b >> shift) & 0xff);
			difference += va > vb ? va - vb : vb - va;
		}
		return difference > ShipPictureTolerance;
	};

	const int total  = ShipPictureWidth * ShipPictureHeight;
	const int needed = (total * ShipPictureMinMatchPercent + 99) / 100;
	int match     = 0;
	int processed = 0;
	for (int y = 0; y < ShipPictureHeight; ++y) {
		const auto* srow =
		        sbase + static_cast<size_t>(y) * source_width;
		const auto* lrow = art.low.data() +
		                   static_cast<size_t>(y) * ShipPictureWidth;
		for (int x = 0; x < ShipPictureWidth; ++x) {
			if (!differs(srow[x], lrow[x])) {
				++match;
			}
			++processed;
			// 已经达到门槛：后面怎么比都不影响"命中"这个结论，计数到此为止，
			// 逐像素的绘制判定会在下一段自己重算。
			if (match >= needed) {
				break;
			}
			// 剩下的像素即使全部命中也凑不够门槛：这张图不可能命中，提前退出。
			// 港口稳态下二十多张船图逐帧核对两个槽位，绝大多数在前一两行出局。
			if (match + (total - processed) < needed) {
				return;
			}
		}
		if (match >= needed) {
			break;
		}
	}

	if (match < needed) {
		return;
	}

	const int high_stride = ShipPictureWidth * HdScale;
	for (int y = 0; y < ShipPictureHeight; ++y) {
		const auto* srow = sbase + static_cast<size_t>(y) * source_width;
		const auto* lrow = art.low.data() +
		                   static_cast<size_t>(y) * ShipPictureWidth;
		const auto* hrow = art.high.data() +
		                   static_cast<size_t>(y * HdScale) * high_stride;
		auto* drow = destination +
		             static_cast<size_t>(slot.y + y) * HdScale *
		                     destination_stride +
		             slot.x * HdScale;
		for (int x = 0; x < ShipPictureWidth; ++x) {
			if (differs(srow[x], lrow[x])) {
				continue;
			}
			const auto* tile = hrow + x * HdScale;
			auto* block      = drow + x * HdScale;
			for (int dy = 0; dy < HdScale; ++dy) {
				auto* out = block +
				            static_cast<size_t>(dy) * destination_stride;
				const auto* row = tile +
				                  static_cast<size_t>(dy) * high_stride;
				for (int dx = 0; dx < HdScale; ++dx) {
					// alpha 低于一半视为透明，保留游戏原像素。
					if ((row[dx] >> 24) < 128) {
						continue;
					}
					out[dx] = row[dx] | 0xff000000u;
				}
			}
		}
	}
}

void draw_ship_pictures(const uint32_t* source, const int source_width,
                        uint32_t* destination, const int destination_stride)
{
	if (source_width != VgaWidth) {
		return;
	}
	preload_ship_arts();
	for (const auto& art : ship_arts) {
		for (const auto& slot : ShipSlots) {
			draw_ship_at_slot(art, slot, source, source_width, destination,
			                  destination_stride);
		}
	}
}

} // namespace

// 主菜单判别：直接读屏幕上的文字格，按 1.PAT 记录翻译成 Unicode，再找
// “開始新航海”。不需要参考图，也不需要事先学习——文字格可读的那一刻
// 就能判出来，比整屏比对更早。
bool screen_text_contains(const char32_t* needle, const bool simplified)
{
	size_t length = 0;
	while (needle[length] != 0) {
		++length;
	}
	if (length == 0) {
		return false;
	}

	std::map<uint16_t, std::vector<const TextCell*>> rows;
	for (const auto& cell : text_cells) {
		if (!cell.known) {
			continue;
		}
		rows[cell.y].push_back(&cell);
	}
	for (auto& row : rows) {
		auto& cells = row.second;
		std::sort(cells.begin(), cells.end(),
		          [](const TextCell* a, const TextCell* b) {
			          return a->x < b->x;
		          });
		std::u32string line;
		line.reserve(cells.size());
		for (const auto* cell : cells) {
			const auto code = simplified
			                          ? SEA2_HD_GlyphSimplified(cell->record)
			                          : SEA2_HD_GlyphTraditional(cell->record);
			line.push_back(code != 0 ? static_cast<char32_t>(code)
			                         : static_cast<char32_t>('?'));
		}
		if (line.find(needle) != std::u32string::npos) {
			return true;
		}
	}
	return false;
}

bool main_menu_text_matches()
{
	// 開始新航海 / 开始新航海
	static constexpr char32_t Title[] = {0x958B, 0x59CB, 0x65B0, 0x822A,
	                                     0x6D77, 0};
	static constexpr char32_t TitleSimplified[] = {0x5F00, 0x59CB, 0x65B0,
	                                               0x822A, 0x6D77, 0};
	return screen_text_contains(Title, false) ||
	       screen_text_contains(Title, true) ||
	       screen_text_contains(TitleSimplified, false) ||
	       screen_text_contains(TitleSimplified, true);
}

// 酒馆赌博场景判别：菜单里有“二十一点”（繁/简）。菜单一出现文字格就可读，
// 比整屏底图比对更早、更稳定。
bool gambling_text_matches()
{
	static constexpr char32_t TitleTraditional[] = {0x4E8C, 0x5341, 0x4E00,
	                                               0x9EDE, 0};
	static constexpr char32_t TitleSimplified[]  = {0x4E8C, 0x5341, 0x4E00,
	                                               0x70B9, 0};
	return screen_text_contains(TitleTraditional, false) ||
	       screen_text_contains(TitleTraditional, true) ||
	       screen_text_contains(TitleSimplified, false) ||
	       screen_text_contains(TitleSimplified, true);
}

// 每个场景一条独立的整屏图入口，只挑自己那张参考图。共用的是底层的
// 颜色投票 / 逐格校验 / HD 粘贴，场景判断与调用时机由外层负责。
void draw_newgame_picture(const uint32_t* source, const int source_width,
                          uint32_t* destination, const int destination_stride)
{
	for (auto& art : scene_pictures) {
		if (art.masked && art.folder == "NEWGAME") {
			draw_frame_picture(art, source, source_width, destination,
			                   destination_stride);
		}
	}
}

void draw_gambling_picture(const uint32_t* source, const int source_width,
                           uint32_t* destination, const int destination_stride)
{
	for (auto& art : scene_pictures) {
		if (art.masked && art.folder == "GRAPH" &&
		    art.name == "graph-027-640x400") {
			draw_frame_picture(art, source, source_width, destination,
			                   destination_stride);
		}
	}
}

void draw_port_picture(const uint32_t* source, const int source_width,
                       uint32_t* destination, const int destination_stride)
{
	for (auto& art : scene_pictures) {
		if (art.masked && art.folder == "FRAMES" && art.name == "port") {
			draw_frame_picture(art, source, source_width, destination,
			                   destination_stride);
		}
	}
}

void draw_sea_picture(const uint32_t* source, const int source_width,
                      uint32_t* destination, const int destination_stride)
{
	for (auto& art : scene_pictures) {
		if (art.masked && art.folder == "FRAMES" && art.name == "sea") {
			draw_frame_picture(art, source, source_width, destination,
			                   destination_stride);
		}
	}
}

// 建筑里打开人物情报、菜单之类的面板时，面板窗口会整块压住内景那一小块。
// 这时内景当然认不出来，但人并没有离开建筑；不能把它算成 miss。
#pragma endregion

// ============================================================================
// 模块 10 · 内景画面、graph 素材与是否框
// 内景图绘制、graph 锚点匹配与绘制、是/否选择框检测与绘制。
// ============================================================================
#pragma region Module 10 - Interior, graph art and yes/no box
bool window_covers_scene_probe()
{
	for (size_t i = 0; i < window_rect_count; ++i) {
		const auto& window = window_rects[i];
		if (window.x < SceneProbeX + SceneProbeWidth &&
		    SceneProbeX < window.x + window.width &&
		    window.y < SceneProbeY + SceneProbeHeight &&
		    SceneProbeY < window.y + window.height) {
			return true;
		}
	}
	return false;
}

// 内景探测矩形（(104,56) 136x112）这一帧是否被重新画过。港口稳态下进入
// 建筑不一定伴随整屏黑屏，场景探针不会重启；用它给内景识别补一个触发点。
bool scene_probe_rect_changed(const uint32_t* source, const int source_width)
{
	static std::array<uint32_t, SceneProbeWidth * SceneProbeHeight> previous = {};
	static bool valid = false;
	bool changed      = !valid;
	valid             = true;
	for (int y = 0; y < SceneProbeHeight; ++y) {
		const auto* srow =
		        source + static_cast<size_t>(SceneProbeY + y) * source_width +
		        SceneProbeX;
		auto* prow = previous.data() +
		             static_cast<size_t>(y) * SceneProbeWidth;
		if (!changed &&
		    std::memcmp(srow, prow, SceneProbeWidth * sizeof(uint32_t)) != 0) {
			changed = true;
		}
		std::memcpy(prow, srow, SceneProbeWidth * sizeof(uint32_t));
	}
	return changed;
}

// 建筑菜单文字识别：进建筑时菜单不被遮挡，文字格可读后就能用当前画面
// 文字签名去查“文字签名 → SCENES 内景图”映射表，直接只核对/绘制对应的
// 一张内景图，不再每帧遍历 16 张；映射表查不到（首次遇到某建筑、或淡入
// 最初几帧文字还没登记）时才回退遍历全部 SCENES 图作兜底，匹配成功后把
// 这次的文字签名与图名记进映射表，之后再进同一菜单直接命中。
struct BuildingTextBinding {
	uint64_t signature  = 0;
	std::string scene_name = {};
};
std::vector<BuildingTextBinding> building_text_bindings = {};
const ScenePictureArt* building_last_interior_art        = nullptr;
constexpr size_t BuildingTextMaxBindings = 128;
constexpr size_t BuildingTextMinCells    = 3;

const ScenePictureArt* find_scene_interior_art(const std::string& name)
{
	for (const auto& art : scene_pictures) {
		if (!art.masked && art.folder == "SCENES" && art.name == name) {
			return &art;
		}
	}
	return nullptr;
}

void append_utf8(std::string& out, const uint32_t code)
{
	if (code == 0) {
		out.push_back('?');
	} else if (code < 0x80) {
		out.push_back(static_cast<char>(code));
	} else if (code < 0x800) {
		out.push_back(static_cast<char>(0xc0 | (code >> 6)));
		out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
	} else if (code < 0x10000) {
		out.push_back(static_cast<char>(0xe0 | (code >> 12)));
		out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
		out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
	} else {
		out.push_back(static_cast<char>(0xf0 | (code >> 18)));
		out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3f)));
		out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
		out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
	}
}

struct BuildingTextSnapshot {
	uint64_t signature = 0;
	std::string preview = {};
};

BuildingTextSnapshot building_text_snapshot()
{
	struct Item {
		uint16_t y;
		uint16_t x;
		uint16_t record;
	};
	std::vector<Item> items = {};
	for (const auto& cell : text_cells) {
		if (!cell.known || cell.record == 0 || !cell.verified) {
			continue;
		}
		// seen_this_frame 在上一帧文字管线里置位；层1绘制发生时它正代表
		// 当前画面上仍可读的文字格，旧画面的残留格不会混进来。
		if (!cell.seen_this_frame && !cell.pointer_hidden) {
			continue;
		}
		items.push_back({cell.y, cell.x, cell.record});
	}
	BuildingTextSnapshot snapshot = {};
	if (items.size() < BuildingTextMinCells) {
		return snapshot;
	}
	std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
		if (a.y != b.y) {
			return a.y < b.y;
		}
		return a.x < b.x;
	});
	uint64_t hash  = 1469598103934665603ull;
	uint16_t last_y = 0xffff;
	std::string preview;
	for (const auto& item : items) {
		if (item.y != last_y) {
			hash ^= 0x1fu;
			hash *= 1099511628211ull;
			if (!preview.empty() && preview.size() < 120) {
				preview += " / ";
			}
			last_y = item.y;
		}
		hash ^= item.record;
		hash *= 1099511628211ull;
		if (preview.size() < 120) {
			auto code = SEA2_HD_GlyphSimplified(item.record);
			if (code == 0) {
				code = SEA2_HD_GlyphTraditional(item.record);
			}
			append_utf8(preview, code);
		}
	}
	snapshot.signature = hash != 0 ? hash : 1;
	snapshot.preview   = std::move(preview);
	return snapshot;
}

const ScenePictureArt* building_art_for_signature(const uint64_t signature)
{
	if (signature == 0) {
		return nullptr;
	}
	for (const auto& binding : building_text_bindings) {
		if (binding.signature == signature) {
			return find_scene_interior_art(binding.scene_name);
		}
	}
	return nullptr;
}

void learn_building_text_binding(const uint64_t signature,
                                 const std::string& scene_name,
                                 const std::string& preview)
{
	if (signature == 0 || scene_name.empty()) {
		return;
	}
	for (auto& binding : building_text_bindings) {
		if (binding.signature == signature) {
			binding.scene_name = scene_name;
			return;
		}
	}
	if (building_text_bindings.size() >= BuildingTextMaxBindings) {
		return;
	}
	building_text_bindings.push_back({signature, scene_name});
	LOG_MSG("SEA2HD: building text -> %s (sig %016llx, text: %s)",
	        scene_name.c_str(), static_cast<unsigned long long>(signature),
	        preview.c_str());
}

void draw_scene_interior_pictures(const uint32_t* source,
                                  const int source_width,
                                  uint32_t* destination,
                                  const int destination_stride)
{
	// INTDIAG 诊断（定案后回收）：建筑内 dirty 帧（转场重画）在本函数的
	// 两个出口各打一行：内景 miss 数、探矩形是否被窗口盖住、退出转场章
	// 龄（-1=从未盖章，0=本帧刚盖）、锁定状态、未到期保高清掩码数、
	// 本帧是否发生建筑翻转。
	const bool intdiag = frame_writes_seen && scene_in_building;
	const auto intdiag_dump = [&]() {
		if (!intdiag) {
			return;
		}
		int active_masks = 0;
		for (size_t i = 0; i < keep_mask_count; ++i) {
			if (sea2_hd_frame_index < keep_masks[i].expire_frame) {
				++active_masks;
			}
		}
		const int force_age =
		        scene_exit_hd_force_frame == ~0ull
		            ? -1
		            : static_cast<int>(sea2_hd_frame_index -
		                              scene_exit_hd_force_frame);
		sea2_trace_event(
		    "INTDIAG miss=%d probe_covered=%d force_age=%d locked=%d "
		    "masks=%d flipped=%d",
		    interior_miss_frames, window_covers_scene_probe() ? 1 : 0,
		    force_age, building_locked_interior.art != nullptr ? 1 : 0,
		    active_masks, intdiag && !scene_in_building ? 1 : 0);
	};
	// 建筑内是港口的子场景：只有港口，或者刚从港口黑屏淡入的识别期，
	// 才可能看到内景。读档界面、主菜单等其它画面偶尔也能拼出某张内景，
	// 一律不认。
	const bool port_context =
	        sea2_scene == Sea2Scene::Port ||
	        (scene_probe_pending && scene_before_black == Sea2Scene::Port) ||
	        // 已经识别为建筑内景：即使整屏被判成 Other（建筑画面没有日期），
	        // 也要继续按港口子状态绘制内景，不能因为识别期结束就停掉。
	        scene_in_building;
	if (!port_context) {
		building_locked_interior = {};
		return;
	}
	// 进入建筑一定跟着一次黑屏，所以只有识别期、以及港口确认后的 30 帧里
	// 匹配到内景才算"进建筑"；之后画面稳定为港口，不再参与内景判别。
	// 港口画面中途偶尔也能拼出某张内景，不能借这一帧就换场景。
	const bool entry_window = scene_probe_pending ||
	                          building_probe_frames > 0;
	// 港口稳态下（没有黑屏、探针早已结束）进入建筑时，上面的窗口不会打开，
	// 内景永远不会被识别。此时如果探测矩形这一帧确实被重新画过，就再尝试
	// 识别一次；识别门槛很严（颜色一一对应 + 覆盖率），地图滚动不会命中。
	const bool steady_retry =
	        sea2_scene == Sea2Scene::Port && !entry_window &&
	        !scene_in_building &&
	        scene_probe_rect_changed(source, source_width);
	if (!scene_in_building && !entry_window && !steady_retry) {
		return;
	}
	// 建筑内景已锁定：它固定在 (104,56) 且直到下次黑屏换场景都不会改变，
	// 直接按锁定结果贴高清，不再识别/遍历任何 SCENES 图。
	if (building_locked_interior.art != nullptr) {
		draw_scene_picture_cached(source, source_width, destination,
		                          destination_stride);
		building_last_interior_art = building_locked_interior.art;
		scene_in_building          = true;
		interior_miss_frames       = 0;
		if (!scene_probe_pending && building_probe_frames > 0) {
			--building_probe_frames;
		}
		intdiag_dump();
		return;
	}
	const auto text = building_text_snapshot();
	// 1) 映射表命中，或仍在建筑内时先用上次命中的那张图核对；
	// 2) 只有查不到/核对失败才回退遍历全部 SCENES 图作兜底。
	const ScenePictureArt* preferred = nullptr;
	if (text.signature != 0) {
		preferred = building_art_for_signature(text.signature);
	}
	if (preferred == nullptr && scene_in_building) {
		preferred = building_last_interior_art;
	}
	if (preferred != nullptr && !preferred->masked &&
	    preferred->folder == "SCENES") {
		draw_scene_picture(*preferred, source, source_width, destination,
		                   destination_stride);
	}
	if (scene_picture_art == nullptr) {
		for (const auto& art : scene_pictures) {
			if (&art == preferred || art.masked || art.folder != "SCENES") {
				continue;
			}
			draw_scene_picture(art, source, source_width, destination,
			                   destination_stride);
			if (scene_picture_art != nullptr) {
				break;
			}
		}
	}
	if (scene_picture_art != nullptr) {
		building_last_interior_art = scene_picture_art;
		learn_building_text_binding(text.signature, scene_picture_art->name,
		                            text.preview);
		scene_in_building    = true;
		interior_miss_frames = 0;
	} else if (scene_in_building) {
		// 面板压在内景上时认不出来是正常的，等人把面板关掉还能重新命中。
		if (window_covers_scene_probe()) {
			interior_miss_frames = 0;
		} else {
			++interior_miss_frames;
			// 转场期盖章：miss 帧里第1层对保高清掩码区无条件画高清。触发
			// 翻转的帧与第 3 次 miss 递增同帧，章已盖好，无需单独再盖。
			scene_exit_hd_force_frame = sea2_hd_frame_index;
		}
		// 露在明面上还连续几帧认不出，才当作离开了建筑；随后再给内景一段
		// 重新命中的机会，避免一次遮挡/重绘就让建筑内景永久失效。
		if (interior_miss_frames >= 3) {
			scene_in_building     = false;
			building_locked_interior = {};
			interior_miss_frames  = 0;
			building_probe_frames = SceneBuildingEnterFrames;
			// 离开建筑：丢掉建筑内的窗口记录即可让港口底图当帧恢复高清。
			// 注意只清窗口，不动写入累积 / 候选 / dirty：那些是写追踪的
			// 现场状态，清掉会让港口框体的基准重建滞后，反而使被对话框
			// 覆盖的那块底图长期判成"已重画"而一直退回低清。
			window_rect_count    = 0;
			window_occludes_valid = false;
		}
	}
	// 识别期不倒数，从港口定案那一刻起才开始数。
	if (!scene_in_building && !scene_probe_pending && building_probe_frames > 0) {
		--building_probe_frames;
	}
	intdiag_dump();
}

// ---------------------------------------------------------------
// GRAPH 管线：游戏直接贴出来的整块位图窗口（建筑内价格计算器、事件插画等）。
//
// 这些图只在建筑内出现，位置固定：命中一次后记住落点，之后每帧只在该落点
// 原地用 16 个锚点 + 整图一致率核对，不再整屏搜索。首次遇到（还没记住落点）
// 时才用粗到精搜索兜底：步长 4 粗扫挑候选，再在候选 ±3 内步长 1 精修。
//
// 目录约定：
//   assets/original/GRAPH/<名字>.png   游戏原始分辨率的基准图（尺寸即图片尺寸）
//   assets/hd/GRAPH/<名字>.png         4 倍高清图，可带 alpha（alpha<50% 不写）
// 高清图暂时可以没有：仍然识别并打 GRAPHMATCH 日志，只是不绘制。
// ---------------------------------------------------------------
constexpr int GraphMatchTolerance  = 8;   // 单通道允许偏差
// 整图一致率只作辅助：计算器显示区是玩家实时输入的数字，必然和参考图
// 不同，真正的判据是 16 个锚点全部命中。
constexpr int GraphMatchMinPercent = 60;  // 整图逐像素一致率下限
constexpr int GraphAnchorMin       = 10;  // 16 个锚点至少要命中几个
// 位置固定的位图窗口（计算器、事件插画等）：命中一次后记住落点，之后只在
// 该落点原地核对，不再做整屏搜索。首次遇到（尚未记住落点）才用粗到精搜索
// 兜底：步长 8 用 5x5 块均色粗扫挑候选，再在候选 ±7 内步长 1 精修并整图确认。
constexpr int GraphCoarseStep        = 8;
constexpr int GraphCoarsePatchRadius = 2;    // 粗扫色块半径：5x5 均值
constexpr int GraphCoarseTolerance   = 120;  // 三通道均值绝对差之和上限
constexpr int GraphCoarseCandidates  = 48;   // 每张图保留的候选位置数
// 兜底盲搜的固定节拍（约 1 秒一次）。真正的触发点是窗口集合变化/进入建筑。
constexpr int GraphIdleSearchInterval = 120;
constexpr int GraphSearchMinGap       = 8;  // 两次兜底搜索至少间隔的合成帧数

struct GraphAnchorPoint {
	int x = 0;
	int y = 0;
	// 参考图锚点周围 5x5 块相对参考图左上角的裁剪范围与控制点平均色。
	int x0 = 0;
	int y0 = 0;
	int x1 = 0;
	int y1 = 0;
	std::array<int, 3> average = {};
};

// 实测确认的固定落点表；留空时由首次命中自动学习并打日志，之后运行期间
// 一直沿用学到的落点，也可以把日志里的坐标填到这里固定下来。
struct GraphFixedSlot {
	const char* name;
	int x;
	int y;
};
constexpr GraphFixedSlot GraphFixedSlots[] = {
        {"", -1, -1},
};

struct GraphArt {
	std::string name   = {};
	int width          = 0;
	int height         = 0;
	std::vector<uint32_t> low  = {};
	std::vector<uint32_t> high = {};  // 4x，0xAARRGGBB
	// 16 个锚点在参考图内的偏移，加载时算一次，搜索/核对着不再重复乘除。
	std::array<GraphAnchorPoint, 16> anchors = {};
	// 已知落点（VGA 帧坐标），-1 表示尚未命中/学习过。命中后长期保留，
	// 即使这张图暂时不在画面上，下次也在同一位置核对。
	int x = -1;
	int y = -1;
	// 本帧是否在画面上核实到这张图（plan_layer_claims 只对上一帧核实到的
	// 占位核对，避免每帧把所有已学习图都整图比一遍）。
	bool matched = false;
};

// 建筑内计算器（graph-001）只在建筑内出现；其余 GRAPH 图是事件插画，允许在
// 航海 / 战斗等场景出现。
bool graph_art_is_building_only(const GraphArt& art)
{
	return art.name.rfind("graph-001-", 0) == 0;
}

void build_graph_anchors(GraphArt& art)
{
	for (int gy = 0; gy < 4; ++gy) {
		for (int gx = 0; gx < 4; ++gx) {
			GraphAnchorPoint anchor = {};
			anchor.x = art.width * (gx * 2 + 1) / 8;
			anchor.y = art.height * (gy * 2 + 1) / 8;
			const int x0 = std::max(0, anchor.x - GraphCoarsePatchRadius);
			const int x1 = std::min(art.width, anchor.x + GraphCoarsePatchRadius + 1);
			const int y0 = std::max(0, anchor.y - GraphCoarsePatchRadius);
			const int y1 = std::min(art.height, anchor.y + GraphCoarsePatchRadius + 1);
			anchor.x0 = x0;
			anchor.y0 = y0;
			anchor.x1 = x1;
			anchor.y1 = y1;
			const int area = std::max(1, (x1 - x0) * (y1 - y0));
			std::array<int, 3> sum = {};
			for (int y = y0; y < y1; ++y) {
				const auto* row =
				        art.low.data() + static_cast<size_t>(y) * art.width;
				for (int x = x0; x < x1; ++x) {
					for (auto c = 0; c < 3; ++c) {
						sum[c] += static_cast<int>((row[x] >> (c * 8)) & 0xff);
					}
				}
			}
			for (auto c = 0; c < 3; ++c) {
				anchor.average[c] = sum[c] / area;
			}
			art.anchors[static_cast<size_t>(gy * 4 + gx)] = anchor;
		}
	}
}

std::vector<GraphArt> graph_arts = {};
bool graph_arts_attempted        = false;
// 独立的搜索节拍：合成帧号在静态画面上可能长期不动，不能拿它当计时。
int graph_search_tick            = 0;
int graph_last_search_tick       = -1000000;
// 上一次搜索时的窗口集合签名：窗口进出（菜单 / 计算器这类位图窗口最可能
// 随它出现）会立刻触发一次搜索，其余时间只按兜底节拍。
uint64_t graph_search_signature  = 0;
bool graph_search_signature_valid = false;
// 未定位的事件插画按轮转每次只搜一张，避免建筑内每轮把 14 张图全部扫一遍。
int graph_unlocated_cursor = 0;

void reset_graph_arts()
{
	graph_arts.clear();
	graph_arts_attempted = false;
}

void preload_graph_arts()
{
	if (graph_arts_attempted) {
		return;
	}
	graph_arts_attempted = true;

	const auto dir = assets_original_root / "GRAPH";
	std::error_code error;
	if (!std::filesystem::is_directory(dir, error)) {
		return;
	}
	std::vector<std::string> names = {};
	for (const auto& file : std::filesystem::directory_iterator(dir, error)) {
		names.push_back(file.path().filename().string());
	}
	if (error) {
		return;
	}
	std::sort(names.begin(), names.end());

	constexpr size_t PngSuffixLen = 4;
	for (const auto& name : names) {
		if (name.size() <= PngSuffixLen ||
		    name.compare(name.size() - PngSuffixLen, PngSuffixLen, ".png") != 0) {
			continue;
		}
		// 是/否选择框也放在这个目录，但它有专用管线（第三层，最后覆盖），
		// 不能再被当成普通 GRAPH 窗口参与遮挡判定。
		if (name.compare(0, 5, "yesno") == 0) {
			continue;
		}
		const auto low_path = (dir / name).string();
		auto* loaded        = IMG_Load(low_path.c_str());
		if (!loaded) {
			continue;
		}
		const int width  = loaded->w;
		const int height = loaded->h;
		SDL_FreeSurface(loaded);
		if (width <= 0 || height <= 0 || width > VgaWidth ||
		    height > VgaHeight) {
			continue;
		}
		// 640x400 的整屏图由 FRAMES 管线负责，这里只处理整块小窗口，
		// 顺带省掉一大片无意义的搜索成本。
		if (width * height * 2 > VgaWidth * VgaHeight) {
			continue;
		}
		GraphArt art   = {};
		art.name       = name.substr(0, name.size() - PngSuffixLen);
		art.width      = width;
		art.height     = height;
		if (!load_shop_png(low_path, width, height, art.low)) {
			continue;
		}
		build_graph_anchors(art);
		for (const auto& slot : GraphFixedSlots) {
			if (slot.x >= 0 && slot.y >= 0 && art.name == slot.name) {
				art.x = slot.x;
				art.y = slot.y;
				break;
			}
		}
		const auto high_path = (assets_root / "GRAPH" / name).string();
		if (std::filesystem::is_regular_file(high_path)) {
			if (!load_picture_png_rgba(high_path, width * HdScale,
			                           height * HdScale, art.high)) {
				LOG_WARNING("SEA2HD: GRAPH picture %s has an unusable HD image",
				            art.name.c_str());
				art.high.clear();
			}
		}
		LOG_MSG("SEA2HD: Loaded GRAPH picture %s (%dx%d)%s", art.name.c_str(),
		        width, height, art.high.empty() ? " [no HD]" : "");
		graph_arts.push_back(std::move(art));
	}
}

bool graph_pixel_close(const uint32_t a, const uint32_t b)
{
	for (auto channel = 0; channel < 3; ++channel) {
		const auto shift = channel * 8;
		const auto x     = static_cast<int>((a >> shift) & 0xff);
		const auto y     = static_cast<int>((b >> shift) & 0xff);
		if (std::abs(x - y) > GraphMatchTolerance) {
			return false;
		}
	}
	return true;
}

// 16 个锚点里命中几个。搜索时先用它给每个落点打分，只有得分最高的位置
// 才做逐像素确认，比“每个位置都逐像素比”便宜两个数量级。
int graph_anchor_hits(const GraphArt& art, const uint32_t* source,
                      const int source_width, const int ox, const int oy)
{
	int hits = 0;
	for (int i = 0; i < 16; ++i) {
		const int rx = art.anchors[i].x;
		const int ry = art.anchors[i].y;
		const auto* srow =
		        source + static_cast<size_t>(oy + ry) * source_width + ox;
		if (graph_pixel_close(
		            srow[rx],
		            art.low[static_cast<size_t>(ry) * art.width + rx])) {
			++hits;
		}
	}
	return hits;
}

// 整帧三通道积分图：粗扫时用来 O(1) 取任意 5x5 块平均色。一轮搜索只建一次。
struct GraphBlurFrame {
	int width = 0;
	int height = 0;
	std::array<std::vector<int>, 3> integral = {};
};

void build_graph_blur_frame(const uint32_t* source, const int width,
                            const int height, GraphBlurFrame& blur)
{
	blur.width  = width;
	blur.height = height;
	const int stride = width + 1;
	const size_t size = static_cast<size_t>(stride) * (height + 1);
	for (auto c = 0; c < 3; ++c) {
		blur.integral[static_cast<size_t>(c)].assign(size, 0);
	}
	for (int y = 0; y < height; ++y) {
		const auto* row = source + static_cast<size_t>(y) * width;
		std::array<int, 3> row_sum = {};
		for (int x = 0; x < width; ++x) {
			const uint32_t pixel = row[x];
			for (auto c = 0; c < 3; ++c) {
				row_sum[static_cast<size_t>(c)] +=
				        static_cast<int>((pixel >> (c * 8)) & 0xff);
				blur.integral[static_cast<size_t>(c)]
				             [static_cast<size_t>(y + 1) * stride + (x + 1)] =
				        blur.integral[static_cast<size_t>(c)]
				                     [static_cast<size_t>(y) * stride + (x + 1)] +
				        row_sum[static_cast<size_t>(c)];
			}
		}
	}
}

int graph_blur_average(const GraphBlurFrame& blur, const int x0, const int y0,
                       const int x1, const int y1, const int channel)
{
	const int stride = blur.width + 1;
	const auto& ii   = blur.integral[static_cast<size_t>(channel)];
	const int sum =
	        ii[static_cast<size_t>(y1) * stride + x1] -
	        ii[static_cast<size_t>(y0) * stride + x1] -
	        ii[static_cast<size_t>(y1) * stride + x0] +
	        ii[static_cast<size_t>(y0) * stride + x0];
	return sum / ((x1 - x0) * (y1 - y0));
}

// 粗扫专用：比较 16 个锚点周围 5x5 块平均色，对细节插画偏移几个像素也不敏感。
int graph_anchor_score_coarse(const GraphArt& art, const GraphBlurFrame& blur,
                              const int ox, const int oy)
{
	int score = 0;
	for (int i = 0; i < 16; ++i) {
		const auto& anchor = art.anchors[static_cast<size_t>(i)];
		int diff = 0;
		for (auto c = 0; c < 3; ++c) {
			const int frame_avg = graph_blur_average(
			        blur, ox + anchor.x0, oy + anchor.y0,
			        ox + anchor.x1, oy + anchor.y1, static_cast<int>(c));
			diff += std::abs(frame_avg -
			                 anchor.average[static_cast<size_t>(c)]);
		}
		if (diff <= GraphCoarseTolerance) {
			++score;
		}
	}
	return score;
}

int graph_match_percent(const GraphArt& art, const uint32_t* source,
                        const int source_width, const int ox, const int oy);

// 还没有固定落点时用一次粗到精搜索找位置：步长 8 用块均色粗扫保留得分最高
// 的若干候选，再在每个候选 ±7 内步长 1 精修并用整图一致率确认。
// 找到后更新 art.x/art.y，后续帧只在该位置原地核对。
bool graph_locate_art(GraphArt& art, const uint32_t* source,
                      const int source_width, const GraphBlurFrame& blur,
                      const int min_x = 0, const int min_y = 0)
{
	const int max_x = VgaWidth - art.width;
	const int max_y = VgaHeight - art.height;
	if (max_x < min_x || max_y < min_y) {
		return false;
	}
	struct Candidate {
		int score = 0;
		int x     = 0;
		int y     = 0;
	};
	std::array<Candidate, GraphCoarseCandidates> candidates = {};
	int candidate_count = 0;
	int worst_index     = 0;
	for (int oy = min_y; oy <= max_y; oy += GraphCoarseStep) {
		for (int ox = min_x; ox <= max_x; ox += GraphCoarseStep) {
			const int score =
			        graph_anchor_score_coarse(art, blur, ox, oy);
			if (candidate_count < GraphCoarseCandidates) {
				candidates[static_cast<size_t>(candidate_count++)] = {score, ox, oy};
				if (candidate_count == GraphCoarseCandidates) {
					worst_index = 0;
					for (int i = 1; i < candidate_count; ++i) {
						if (candidates[static_cast<size_t>(i)].score <
						    candidates[static_cast<size_t>(worst_index)].score) {
							worst_index = i;
						}
					}
				}
			} else if (score >
			           candidates[static_cast<size_t>(worst_index)].score) {
				candidates[static_cast<size_t>(worst_index)] = {score, ox, oy};
				worst_index = 0;
				for (int i = 1; i < candidate_count; ++i) {
					if (candidates[static_cast<size_t>(i)].score <
					    candidates[static_cast<size_t>(worst_index)].score) {
						worst_index = i;
					}
				}
			}
		}
	}

	std::sort(candidates.begin(),
	          candidates.begin() + candidate_count,
	          [](const Candidate& a, const Candidate& b) {
		          return a.score > b.score;
	          });

	// 粗扫候选周围 ±7 精修；多个候选可能覆盖同一位置，用临时标记去重。
	static std::vector<uint8_t> seen(static_cast<size_t>(VgaWidth) * VgaHeight, 0);
	std::vector<uint32_t> touched = {};
	int best_percent = -1;
	int best_x       = 0;
	int best_y       = 0;
	int percent_checks = 0;
	constexpr int MaxPercentChecks = 128;
	bool stop_search = false;
	for (int i = 0; i < candidate_count && !stop_search; ++i) {
		const int base_x = candidates[static_cast<size_t>(i)].x;
		const int base_y = candidates[static_cast<size_t>(i)].y;
		for (int dy = -(GraphCoarseStep - 1); dy < GraphCoarseStep && !stop_search;
		     ++dy) {
			const int oy = base_y + dy;
			if (oy < min_y || oy > max_y) {
				continue;
			}
			for (int dx = -(GraphCoarseStep - 1); dx < GraphCoarseStep; ++dx) {
				const int ox = base_x + dx;
				if (ox < min_x || ox > max_x) {
					continue;
				}
				const uint32_t key =
				        static_cast<uint32_t>(oy) * VgaWidth + ox;
				if (seen[key] != 0) {
					continue;
				}
				seen[key] = 1;
				touched.push_back(key);
				if (graph_anchor_hits(art, source, source_width, ox, oy) !=
				    16) {
					continue;
				}
				const int percent =
				        graph_match_percent(art, source, source_width, ox, oy);
				if (percent >= GraphMatchMinPercent &&
				    percent > best_percent) {
					best_percent = percent;
					best_x       = ox;
					best_y       = oy;
					if (percent == 100) {
						stop_search = true;
						break;
					}
				}
				if (++percent_checks >= MaxPercentChecks) {
					stop_search = true;
					break;
				}
			}
		}
	}
	for (const auto key : touched) {
		seen[key] = 0;
	}
	if (best_percent >= GraphMatchMinPercent) {
		art.x = best_x;
		art.y = best_y;
		return true;
	}
	return false;
}

// 参考图左上角落在 (ox, oy) 时，当前画面是否仍是这张图。
int graph_match_percent(const GraphArt& art, const uint32_t* source,
                        const int source_width, const int ox, const int oy)
{
	// 锚点：把参考图均分成 4x4 块，各取中心。先用 16 个点快速排除。
	if (graph_anchor_hits(art, source, source_width, ox, oy) < GraphAnchorMin) {
		return 0;
	}

	int good = 0;
	for (int y = 0; y < art.height; ++y) {
		const auto* srow = source + static_cast<size_t>(oy + y) * source_width + ox;
		const auto* lrow = art.low.data() + static_cast<size_t>(y) * art.width;
		for (int x = 0; x < art.width; ++x) {
			if (graph_pixel_close(srow[x], lrow[x])) {
				++good;
			}
		}
	}
	return good * 100 / (art.width * art.height);
}

// 窗口（对话框等）压在这块上面时不画高清，交给游戏原样显示。
bool graph_covered_by_window(const int x, const int y, const int width,
                             const int height)
{
	for (size_t i = 0; i < window_rect_count; ++i) {
		const auto& window = window_rects[i];
		if (window.lost_frames != 0) {
			continue;
		}
		if (x < window.x + window.width && window.x < x + width &&
		    y < window.y + window.height && window.y < y + height) {
			return true;
		}
	}
	return false;
}

void draw_graph_pictures(const uint32_t* source, const int source_width,
                         uint32_t* destination, const int destination_stride)
{
	if (source_width != VgaWidth) {
		return;
	}
	preload_graph_arts();
	if (graph_arts.empty()) {
		return;
	}

	++graph_search_tick;
	// 计算器/事件插画位置固定：命中一次后记住落点，每帧只在落点原地核对。
	// 只有还没学到落点的图才需要兜底搜索，且限制节拍（窗口集合变化立即
	// 触发，其余按长间隔兜底），不会再出现每 24 帧一次的全屏 1px 扫描。
	const uint64_t window_signature = window_set_hash();
	const bool windows_changed = !graph_search_signature_valid ||
	                             window_signature != graph_search_signature;
	const bool search_gap_ok =
	        graph_search_tick - graph_last_search_tick >= GraphSearchMinGap;
	const bool idle_due =
	        (graph_search_tick % GraphIdleSearchInterval) == 0;
	const bool search_now =
	        (windows_changed && (search_gap_ok || !graph_search_signature_valid)) ||
	        idle_due;
	if (search_now) {
		graph_last_search_tick       = graph_search_tick;
		graph_search_signature       = window_signature;
		graph_search_signature_valid = true;
	}

	// 建筑内计算器（graph-001）固定在右下角：未定位时只在右下象限找。
	// 其余事件插画每次搜索只轮转尝试一张，不再一轮把 14 张全扫一遍。
	bool calculator_unlocated = false;
	if (search_now && scene_in_building) {
		for (const auto& art : graph_arts) {
			if (graph_art_is_building_only(art) && art.x < 0) {
				calculator_unlocated = true;
				break;
			}
		}
	}
	const GraphArt* event_focus = nullptr;
	if (search_now) {
		const size_t count = graph_arts.size();
		for (size_t step = 0; step < count; ++step) {
			const size_t idx =
			        (static_cast<size_t>(graph_unlocated_cursor) + step) % count;
			const auto& art = graph_arts[idx];
			if (art.x >= 0 || graph_art_is_building_only(art)) {
				continue;
			}
			event_focus = &art;
			graph_unlocated_cursor = static_cast<int>((idx + 1) % count);
			break;
		}
	}
	// 只有确实有可搜索的图时，才建一次整帧积分图。
	GraphBlurFrame blur = {};
	bool blur_ready      = false;
	if (search_now && (calculator_unlocated || event_focus != nullptr)) {
		build_graph_blur_frame(source, source_width, VgaHeight, blur);
		blur_ready = true;
	}

	// 计算器这类整块位图窗口也整块覆盖绘制，箭头像素同样要让出来。
	const PointerGuard pointer;

	for (auto& art : graph_arts) {
		if (graph_art_is_building_only(art) && !scene_in_building) {
			art.matched = false;
			continue;
		}
		bool matched = false;
		// 已知落点直接原地核对；落点一直保留，窗口暂时消失也不丢。
		if (art.x >= 0 && art.y >= 0 && art.x + art.width <= VgaWidth &&
		    art.y + art.height <= VgaHeight &&
		    graph_match_percent(art, source, source_width, art.x, art.y) >=
		            GraphMatchMinPercent) {
			matched = true;
		} else if (art.x < 0 && search_now && blur_ready) {
			// 尚未学到落点：粗-精两段搜索兜底；找到后长期复用该坐标。
			if (graph_art_is_building_only(art)) {
				if (scene_in_building) {
					matched = graph_locate_art(art, source, source_width, blur,
					                           VgaWidth / 2, VgaHeight / 2);
				}
			} else if (&art == event_focus) {
				matched = graph_locate_art(art, source, source_width, blur);
			}
			if (matched) {
				LOG_MSG("SEA2HD: GRAPH %s located at (%d,%d)",
				        art.name.c_str(), art.x, art.y);
			}
		}
		art.matched = matched;
		if (!matched) {
			continue;
		}
		if (graph_covered_by_window(art.x, art.y, art.width, art.height)) {
			continue;
		}
		// 这张图整块覆盖底层面板，先撤掉面板那一遍在它范围内猜出的箭头像素。
		clear_pointer_notes(art.x, art.y, art.width, art.height);
		if (art.high.empty()) {
			// 还没有高清图：把这块从底层高清面板手里收回来，按 4 倍最近
			// 邻还原游戏原像素，否则面板高清会整块盖住这个窗口。
			for (int y = 0; y < art.height; ++y) {
				const auto* srow =
				        source + static_cast<size_t>(art.y + y) * source_width +
				        art.x;
				auto* drow = destination +
				             static_cast<size_t>(art.y + y) * HdScale *
				                     destination_stride +
				             art.x * HdScale;
				for (int dy = 0; dy < HdScale; ++dy) {
					auto* out = drow +
					            static_cast<size_t>(dy) * destination_stride;
					for (int x = 0; x < art.width; ++x) {
						const auto pixel = srow[x] & 0x00ffffffu;
						for (int dx = 0; dx < HdScale; ++dx) {
							out[x * HdScale + dx] = pixel;
						}
					}
				}
			}
			continue;
		}

		const int high_stride = art.width * HdScale;
		for (int y = 0; y < art.height; ++y) {
			const auto* hrow =
			        art.high.data() +
			        static_cast<size_t>(y * HdScale) * high_stride;
			auto* drow = destination +
			             static_cast<size_t>(art.y + y) * HdScale *
			                     destination_stride +
			             art.x * HdScale;
			for (int dy = 0; dy < HdScale; ++dy) {
				const auto* src = hrow + static_cast<size_t>(dy) * high_stride;
				auto* out       = drow +
				                  static_cast<size_t>(dy) * destination_stride;
				for (int dx = 0; dx < high_stride; ++dx) {
					const int x = dx / HdScale;
					if (pointer.inside_draw(art.x + x, art.y + y) &&
					    reference_distance(
					            art.low[static_cast<size_t>(y) * art.width + x] &
					                    0x00ffffffu,
					            source[static_cast<size_t>(art.y + y) *
					                           source_width +
					                   art.x + x] &
					                    0x00ffffffu) >
					            PointerDrawTolerance) {
						// 箭头像素：只登记，最终统一由 draw_pointer_overlay()
						// 覆盖到最上层。
						note_pointer_pixel(art.x + x, art.y + y);
					}
					if ((src[dx] >> 24) >= 128) {
						out[dx] = src[dx] & 0x00ffffffu;
					}
				}
			}
		}
	}
}

// ---------------------------------------------------------------
// YESNO 管线：是/否选择框。
//
// 画面层次（由低到高）：
//   1. 全屏底图（FRAMES / NEWGAME）
//   2. 对话框 / 菜单 / 窗口 / 立绘（含窗口恢复与文字）
//   3. 是/否选择框（本管线，最后一块覆盖层）
//   4. 鼠标指针（draw_pointer_overlay，永远最后）
//
// 选择框只在游戏把整块框体写进帧缓冲后才会被识别，它的低清像素一定完整
// 地躺在 source 里（立绘等由本管线之后的绘制负责，不会反过来压住它）。
// 因此这里按“上一次的位置原地核对 → 对不上再全屏搜索”的方式定位，命中
// 后整块覆盖绘制，天然满足“只有鼠标能盖住选择框”。
//
// 选择框有两种状态，只有两个按钮的填充色互换，框体完全一致：
//   默认态：是 粉底蓝字 / 否 绿底橙字
//   按下态：是 绿底橙字 / 否 粉底蓝字（点击“否”之后）
// 两态各用一张基准图、各用一张高清图，命中哪张就画哪张。
//
// 目录约定（与 GRAPH 共用目录，但由本管线单独识别、单独分层绘制）：
//   assets/original/GRAPH/yesno-yes-144x56.png   默认态基准图（尺寸即图片尺寸）
//   assets/original/GRAPH/yesno-no-144x56.png    按下态基准图
//   assets/hd/GRAPH/yesno-yes-144x56.png         默认态 4 倍高清图
//   assets/hd/GRAPH/yesno-no-144x56.png          按下态 4 倍高清图
// 高清图暂时可以没有：仍然识别并打 YESNOMATCH 日志，按 4 倍原始像素覆盖，
// 这样立绘等低层内容不会穿透选择框。
// ---------------------------------------------------------------
// 选择框里“是”按钮的粉色。它只在按钮内部大面积出现，其他画面里顶多几个
// 零散像素，用它当搜索闸门，避免每帧都做整屏搜索。
constexpr uint32_t YesNoPink     = 0x00d261a2u;
constexpr int YesNoPinkMin       = 150;
constexpr int YesNoSearchTick    = 4;    // 未命中时每 4 帧搜一次
constexpr int YesNoMatchPercent  = 70;   // 整图一致率下限
constexpr int YesNoAnchorMin     = 14;   // 16 个锚点至少要命中几个
constexpr int YesNoLogInterval   = 60;

// 两种状态：0 = 默认（是 高亮），1 = 点击“否”（否 高亮）。
constexpr int YesNoStateCount = 2;

GraphArt yesno_arts[YesNoStateCount] = {};
bool yesno_attempted             = false;
int yesno_search_tick            = 0;
int yesno_state                  = -1;   // 上次命中哪种状态
int yesno_x                      = -1;   // 上次命中的位置（两态共用）
int yesno_y                      = -1;
// 粉色按钮在基准图里的左上角，用来把整屏搜索降级成“局部核对”。
int yesno_pink_x[YesNoStateCount] = {-1, -1};
int yesno_pink_y[YesNoStateCount] = {-1, -1};

void reset_yesno_art()
{
	for (auto& art : yesno_arts) {
		art    = GraphArt{};
		art.x  = -1;
		art.y  = -1;
	}
	yesno_attempted   = false;
	yesno_search_tick = 0;
	yesno_state       = -1;
	yesno_x           = -1;
	yesno_y           = -1;
	sea2_yesno_rect_x     = -1;
	sea2_yesno_rect_y     = -1;
	sea2_yesno_rect_w     = 0;
	sea2_yesno_rect_h     = 0;
	sea2_yesno_rect_frame = 0;
	for (int state = 0; state < YesNoStateCount; ++state) {
		yesno_pink_x[state] = -1;
		yesno_pink_y[state] = -1;
	}
}

// 这一像素是否落在当前命中的是/否选择框里。框由 YESNO 管线每帧重画在
// 文字上面；识别端靠它把框里的像素弃权掉。
bool sea2_yesno_box_covers(const int x, const int y)
{
	if (yesno_x < 0 || yesno_y < 0 || yesno_arts[0].width <= 0) {
		return false;
	}
	return x >= yesno_x && x < yesno_x + static_cast<int>(yesno_arts[0].width) &&
	       y >= yesno_y &&
	       y < yesno_y + static_cast<int>(yesno_arts[0].height);
}

void preload_yesno_art()
{
	if (yesno_attempted) {
		return;
	}
	yesno_attempted = true;

	static const char* const names[YesNoStateCount] = {
	        "yesno-yes-144x56", "yesno-no-144x56"};
	for (int state = 0; state < YesNoStateCount; ++state) {
		const auto file     = std::string(names[state]) + ".png";
		const auto low_path = (assets_original_root / "GRAPH" / file).string();
		std::error_code error;
		if (!std::filesystem::is_regular_file(low_path, error)) {
			continue;
		}
		auto* loaded = IMG_Load(low_path.c_str());
		if (!loaded) {
			continue;
		}
		const int width  = loaded->w;
		const int height = loaded->h;
		SDL_FreeSurface(loaded);
		if (width <= 0 || height <= 0 || width > VgaWidth ||
		    height > VgaHeight) {
			continue;
		}
		if (state > 0 && (width != yesno_arts[0].width ||
		                  height != yesno_arts[0].height)) {
			LOG_WARNING("SEA2HD: YESNO %s has a different size",
			            names[state]);
			continue;
		}

		GraphArt art = {};
		art.name     = names[state];
		art.width    = width;
		art.height   = height;
		if (!load_shop_png(low_path, width, height, art.low)) {
			continue;
		}
		build_graph_anchors(art);
		int pink_x = -1;
		int pink_y = -1;
		for (int y = 0; y < height && pink_x < 0; ++y) {
			for (int x = 0; x < width; ++x) {
				if ((art.low[static_cast<size_t>(y) * width + x] &
				     0x00ffffffu) == YesNoPink) {
					pink_x = x;
					pink_y = y;
					break;
				}
			}
		}
		const auto high_path = (assets_root / "GRAPH" / file).string();
		if (std::filesystem::is_regular_file(high_path, error)) {
			if (!load_picture_png_rgba(high_path, width * HdScale,
			                           height * HdScale, art.high)) {
				LOG_WARNING("SEA2HD: YESNO %s has an unusable HD image",
				            names[state]);
				art.high.clear();
			}
		}
		LOG_MSG("SEA2HD: Loaded YESNO picture %s (%dx%d)%s", names[state],
		        width, height, art.high.empty() ? " [no HD]" : "");
		yesno_arts[state] = std::move(art);
		yesno_pink_x[state] = pink_x;
		yesno_pink_y[state] = pink_y;
	}
}

// 粉色系判定：绿通道最小（橙 / 棕系是蓝通道最小），且与参考粉的距离在容差
// 内。精确相等扛不住淡入淡出的调色板压暗，闸门和格子密度共用这条宽松判据。
bool yesno_pinkish(const uint32_t px)
{
	const int r  = static_cast<int>((px >> 16) & 0xff);
	const int g  = static_cast<int>((px >> 8) & 0xff);
	const int b  = static_cast<int>(px & 0xff);
	const int dr = r - 0xd2;
	const int dg = g - 0x61;
	const int db = b - 0xa2;
	return r > g && g < b && dr * dr + dg * dg + db * db <= 130 * 130;
}

// 用粉色当闸门，确认画面上确实有选择框才值得做整屏搜索。
bool yesno_pink_present(const uint32_t* source, const int source_width,
                        const int source_height)
{
	int count = 0;
	for (int y = 0; y < source_height; ++y) {
		const auto* row = source + static_cast<size_t>(y) * source_width;
		for (int x = 0; x < source_width; ++x) {
			if (yesno_pinkish(row[x] & 0x00ffffffu)) {
				if (++count >= YesNoPinkMin) {
					return true;
				}
			}
		}
	}
	return false;
}

// 用粉色按钮块把搜索范围缩到几十像素：先按 16x16 网格找粉色最密的一片，
// 再在它附近做锚点核对。选择框一出现就能在同一帧命中，不必等整屏搜索。
int yesno_match_by_pink(const uint32_t* source, const int source_width,
                        const int source_height)
{
	constexpr int CellSize = 16;
	constexpr int CellCols = (VgaWidth + CellSize - 1) / CellSize;
	constexpr int CellRows = (VgaHeight + CellSize - 1) / CellSize;
	int cells[CellRows][CellCols] = {};
	int best                       = 0;
	for (int y = 0; y < source_height; ++y) {
		const auto* srow = source + static_cast<size_t>(y) * source_width;
		auto* crow       = cells[y / CellSize];
		for (int x = 0; x < source_width; ++x) {
			if (yesno_pinkish(srow[x] & 0x00ffffffu)) {
				const int count = ++crow[x / CellSize];
				if (count > best) {
					best = count;
				}
			}
		}
	}
	if (best < 24) {
		// 临时取证（查"是/否框弃权不生效"后删除）：粉色密度不够。
		if (best > 0 && yesno_search_tick % YesNoLogInterval == 0) {
			sea2_trace_event("YESNOCELLS best=%d need=24", best);
		}
		return -1;
	}
	const int cutoff = std::max(8, best * 3 / 5);
	int cell_x0      = CellCols;
	int cell_y0      = CellRows;
	int cell_x1      = -1;
	int cell_y1      = -1;
	for (int cy = 0; cy < CellRows; ++cy) {
		for (int cx = 0; cx < CellCols; ++cx) {
			if (cells[cy][cx] < cutoff) {
				continue;
			}
			cell_x0 = std::min(cell_x0, cx);
			cell_y0 = std::min(cell_y0, cy);
			cell_x1 = std::max(cell_x1, cx);
			cell_y1 = std::max(cell_y1, cy);
		}
	}
	if (cell_x1 < 0) {
		return -1;
	}
	const int coarse_x = cell_x0 * CellSize;
	const int coarse_y = cell_y0 * CellSize;
	int best_hits      = 0;
	int best_x         = 0;
	int best_y         = 0;
	int best_state     = -1;
	for (int state = 0; state < YesNoStateCount; ++state) {
		if (yesno_arts[state].width <= 0 || yesno_pink_x[state] < 0) {
			continue;
		}
		const int base_x = coarse_x - yesno_pink_x[state];
		const int base_y = coarse_y - yesno_pink_y[state];
		for (int dy = -CellSize; dy <= CellSize; ++dy) {
			for (int dx = -CellSize; dx <= CellSize; ++dx) {
				const int ox = base_x + dx;
				const int oy = base_y + dy;
				if (ox < 0 || oy < 0 ||
				    ox + yesno_arts[state].width > source_width ||
				    oy + yesno_arts[state].height > source_height) {
					continue;
				}
				const auto hits = graph_anchor_hits(
				        yesno_arts[state], source, source_width, ox, oy);
				if (hits > best_hits) {
					best_hits  = hits;
					best_x     = ox;
					best_y     = oy;
					best_state = state;
					if (best_hits == 16) {
						break;
					}
				}
			}
			if (best_hits == 16) {
				break;
			}
		}
		if (best_hits == 16) {
			break;
		}
	}
	if (best_state < 0 || best_hits < YesNoAnchorMin) {
		// 临时取证（查"是/否框弃权不生效"后删除）：锚点不够。
		if (yesno_search_tick % YesNoLogInterval == 0) {
			sea2_trace_event("YESNOANCHOR hits=%d state=%d coarse=%d,%d",
			                 best_hits, best_state, coarse_x, coarse_y);
		}
		return -1;
	}
	const int fn_percent = graph_match_percent(yesno_arts[best_state], source,
	                                           source_width, best_x, best_y);
	if (fn_percent < YesNoMatchPercent) {
		// 临时取证（查"是/否框弃权不生效"后删除）：整图一致率不够。
		if (yesno_search_tick % YesNoLogInterval == 0) {
			sea2_trace_event("YESNOPERCENT x=%d y=%d state=%d pct=%d",
			                 best_x, best_y, best_state, fn_percent);
		}
		return -1;
	}
	yesno_x     = best_x;
	yesno_y     = best_y;
	yesno_state = best_state;
	return best_state;
}

void draw_yesno_picture(const uint32_t* source, const int source_width,
                        const int source_height, uint32_t* destination,
                        const int destination_stride)
{
	if (source_width != VgaWidth) {
		return;
	}
	preload_yesno_art();
	if (yesno_arts[0].width <= 0 || yesno_arts[0].height <= 0) {
		return;
	}
	const int width  = yesno_arts[0].width;
	const int height = yesno_arts[0].height;

	int matched = -1;
	if (yesno_x >= 0 && yesno_y >= 0 && yesno_x + width <= source_width &&
	    yesno_y + height <= source_height) {
		// 先核对上次命中的状态，再核对另一种：两态只差按钮填充色，
		// 命中后不必重新整屏搜索。
		const int first = yesno_state >= 0 ? yesno_state : 0;
		for (int n = 0; n < YesNoStateCount; ++n) {
			const int state = (first + n) % YesNoStateCount;
			if (yesno_arts[state].width <= 0) {
				continue;
			}
			if (graph_match_percent(yesno_arts[state], source, source_width,
			                        yesno_x, yesno_y) >= YesNoMatchPercent) {
				matched = state;
				break;
			}
		}
	}
	++yesno_search_tick;
	if (matched < 0) {
		yesno_x = -1;
		yesno_y = -1;
		// 先按粉色按钮块定位：每帧都做，代价只有几十微秒，选择框出现的
		// 那一帧就能命中。
		matched = yesno_match_by_pink(source, source_width, source_height);
	}
	if (matched < 0 && yesno_search_tick % YesNoSearchTick == 0 &&
	    yesno_pink_present(source, source_width, source_height)) {
		const int max_x    = source_width - width;
		const int max_y    = source_height - height;
		int best_hits      = 0;
		int best_x         = 0;
		int best_y         = 0;
		int best_state     = -1;
		for (int oy = 0; oy <= max_y; ++oy) {
			for (int ox = 0; ox <= max_x; ++ox) {
				for (int state = 0; state < YesNoStateCount; ++state) {
					if (yesno_arts[state].width <= 0) {
						continue;
					}
					const auto hits =
					        graph_anchor_hits(yesno_arts[state], source,
					                          source_width, ox, oy);
					if (hits > best_hits) {
						best_hits  = hits;
						best_x     = ox;
						best_y     = oy;
						best_state = state;
						if (best_hits == 16) {
							break;
						}
					}
				}
				if (best_hits == 16) {
					break;
				}
			}
			if (best_hits == 16) {
				break;
			}
		}
		int percent = 0;
		if (best_hits >= YesNoAnchorMin && best_state >= 0) {
			percent = graph_match_percent(yesno_arts[best_state], source,
			                              source_width, best_x, best_y);
		}
		if (best_hits >= YesNoAnchorMin && percent >= YesNoMatchPercent) {
			yesno_x     = best_x;
			yesno_y     = best_y;
			yesno_state = best_state;
			matched     = best_state;
		} else if (best_hits >= 8 &&
		           yesno_search_tick % YesNoLogInterval == 0) {
		}
	}
	// 临时取证（查"是/否框弃权不生效"后删除）：加载/命中状态变化时各打一条。
	static int fn_last_art_w   = -1;
	static int fn_last_x       = -2;
	static int fn_last_y       = -2;
	static int fn_last_state   = -2;
	static int fn_last_matched = -2;
	const int fn_art_w = yesno_arts[0].width;
	if (fn_art_w != fn_last_art_w || yesno_x != fn_last_x ||
	    yesno_y != fn_last_y || yesno_state != fn_last_state ||
	    matched != fn_last_matched) {
		sea2_trace_event(
		    "YESNO art=%d x=%d y=%d state=%d matched=%d tick=%d pinkxy=%d,%d",
		    fn_art_w, yesno_x, yesno_y, yesno_state, matched,
		    yesno_search_tick, yesno_pink_x[0], yesno_pink_y[0]);
		fn_last_art_w   = fn_art_w;
		fn_last_x       = yesno_x;
		fn_last_y       = yesno_y;
		fn_last_state   = yesno_state;
		fn_last_matched = matched;
	}
	if (matched < 0) {
		return;
	}

	auto& art = yesno_arts[matched];
	art.x     = yesno_x;
	art.y     = yesno_y;

	// 本帧确认命中：把像素级矩形交给第1层环带判定与第2层窗口恢复使用。
	sea2_yesno_rect_x     = yesno_x;
	sea2_yesno_rect_y     = yesno_y;
	sea2_yesno_rect_w     = width;
	sea2_yesno_rect_h     = height;
	sea2_yesno_rect_frame = sea2_hd_frame_index;

	// 这一层要盖住下面所有内容：先撤掉低层在这个矩形里登记的箭头像素，
	// 再由本层按“和参考图不同”重新登记箭头本体，最后统一由指针层贴回。
	clear_pointer_notes(art.x, art.y, width, height);
	const PointerGuard pointer;

	if (art.high.empty()) {
		// 还没有高清图：按 4 倍原始像素整块贴回，保证不被低层穿透。
		for (int y = 0; y < height; ++y) {
			const auto* srow =
			        source + static_cast<size_t>(art.y + y) * source_width +
			        art.x;
			auto* drow = destination +
			             static_cast<size_t>(art.y + y) * HdScale *
			                     destination_stride +
			             art.x * HdScale;
			for (int dy = 0; dy < HdScale; ++dy) {
				auto* out = drow +
				            static_cast<size_t>(dy) * destination_stride;
				for (int x = 0; x < width; ++x) {
					const auto pixel = srow[x] & 0x00ffffffu;
					for (int dx = 0; dx < HdScale; ++dx) {
						out[x * HdScale + dx] = pixel;
					}
				}
			}
		}
		return;
	}

	const int high_stride = width * HdScale;
	for (int y = 0; y < height; ++y) {
		const auto* srow =
		        source + static_cast<size_t>(art.y + y) * source_width + art.x;
		const auto* hrow = art.high.data() +
		                   static_cast<size_t>(y * HdScale) * high_stride;
		auto* drow = destination +
		             static_cast<size_t>(art.y + y) * HdScale *
		                     destination_stride +
		             art.x * HdScale;
		for (int dy = 0; dy < HdScale; ++dy) {
			const auto* src = hrow + static_cast<size_t>(dy) * high_stride;
			auto* out = drow +
			            static_cast<size_t>(dy) * destination_stride;
			for (int dx = 0; dx < high_stride; ++dx) {
				const int x = dx / HdScale;
				if (pointer.inside_draw(art.x + x, art.y + y) &&
				    reference_distance(
				            art.low[static_cast<size_t>(y) * width + x] &
				                    0x00ffffffu,
				            srow[x] & 0x00ffffffu) > PointerDrawTolerance) {
					note_pointer_pixel(art.x + x, art.y + y);
				}
				if ((src[dx] >> 24) >= 128) {
					out[dx] = src[dx] & 0x00ffffffu;
				}
			}
		}
	}
}

// 第3/4层占位：在底层（第1/2层）绘制之前，把本帧确实存在的计算器与是否
// 选择框矩形登记下来，底层在那块区域就不再做逐格归属判定。
//
// 这里用上一帧已确认的位置做一次整块核对，核对不过就不占位。核对是局部
// 比对（一到两张图），比让底层在那块区域逐格跑 belongs() 便宜；位置刚变化
// 的那一帧最多漏占一次，画面不受影响。
#pragma endregion

// ============================================================================
// 模块 11 · 场景合成调度
// plan_layer_claims 与 draw_scene_pictures：按场景决定各高清层的绘制顺序。
// ============================================================================
#pragma region Module 11 - Scene composition dispatch
void plan_layer_claims(const uint32_t* source, const int source_width)
{
	clear_layer_claims();
	if (source_width != VgaWidth) {
		return;
	}
	// GRAPH 管线：计算器只在建筑内，事件插画在建筑/航海/战斗等场景都会出现。
	if (scene_gate_allows_graph_pictures()) {
		preload_graph_arts();
		for (const auto& art : graph_arts) {
			if (graph_art_is_building_only(art) && !scene_in_building) {
				continue;
			}
			if (!art.matched || art.x < 0 || art.y < 0 ||
			    art.x + art.width > VgaWidth ||
			    art.y + art.height > VgaHeight) {
				continue;
			}
			if (graph_match_percent(art, source, source_width, art.x,
			                        art.y) < GraphMatchMinPercent) {
				continue;
			}
			add_layer_claim(art.x, art.y, art.width, art.height);
		}
	}
	preload_yesno_art();
	if (yesno_arts[0].width > 0 && yesno_x >= 0 && yesno_y >= 0 &&
	    yesno_x + yesno_arts[0].width <= VgaWidth &&
	    yesno_y + yesno_arts[0].height <= VgaHeight) {
		for (int state = 0; state < YesNoStateCount; ++state) {
			if (yesno_arts[state].width <= 0) {
				continue;
			}
			if (graph_match_percent(yesno_arts[state], source, source_width,
			                        yesno_x, yesno_y) >= YesNoMatchPercent) {
				add_layer_claim(yesno_x, yesno_y, yesno_arts[state].width,
				                yesno_arts[state].height);
				break;
			}
		}
	}
}

// 逐张比对当前画面：按“参考颜色分组 → 当前帧主导颜色”的一一对应来认，
// 淡入到一半（调色板变暗但颜色之间的对应关系还在）就能认出这张画。不同建筑
// 的画内容不同，同一帧最多只会命中一张。
void draw_scene_pictures(const uint32_t* source, const int source_width,
                         uint32_t* destination, const int destination_stride)
{
	if (source_width != VgaWidth) {
		return;
	}
	preload_scene_pictures();
	// 每帧重新判定：内景命中哪张。
	scene_picture_art = nullptr;

	// 主菜单已经能由文字独立确认：不再做任何整屏图匹配。菜单文字本身
	// 由后面的字形管线照常画成高清。
	if (main_menu_text_matches()) {
		return;
	}

	// 识别期（刚换场景）：只跑内景识别，它是"建筑内"状态的唯一来源；整屏框
	// 一张都不画。classify_scene() 靠日期 / 六框判定，两帧就定案，空窗期
	// 不会比原来的全图投票更长。
	if (scene_gate_detect_phase() || sea2_scene == Sea2Scene::Unknown) {
		draw_scene_interior_pictures(source, source_width, destination,
		                             destination_stride);
	} else if (scene_in_building && sea2_scene != Sea2Scene::Port &&
	           sea2_scene != Sea2Scene::Gambling) {
		// 建筑画面没有日期时整屏会被判成 Other。已经确认在建筑内就继续
		// 绘制内景（港口框此时不在，只有内景高清需要维护）。
		draw_scene_interior_pictures(source, source_width, destination,
		                             destination_stride);
	} else {
		switch (sea2_scene) {
		case Sea2Scene::Port: {
			// 建筑内是港口的子状态：先内景，再港口框。港口图中央窗口
			// alpha=0，不会遮住内景。
			draw_scene_interior_pictures(source, source_width, destination,
			                             destination_stride);
			draw_port_picture(source, source_width, destination,
			                  destination_stride);
			// 计算器属于第3层，必须画在第2层立绘之后（见 SEA2_HD_Composite），
			// 不在这里画。
			break;
		}
		case Sea2Scene::Sailing:
			draw_sea_picture(source, source_width, destination,
			                 destination_stride);
			break;
		case Sea2Scene::NewGame:
			draw_newgame_picture(source, source_width, destination,
			                     destination_stride);
			break;
		case Sea2Scene::Gambling:
			draw_gambling_picture(source, source_width, destination,
			                      destination_stride);
			break;
		default: break;
		}
	}
	// 主菜单只靠文字判别，不再需要参考图。
	if (scene_gate_allows_ship_pictures()) {
		draw_ship_pictures(source, source_width, destination,
		                   destination_stride);
	}
	// 港口与建筑内要跑的管线不同，子状态变化各记一条日志。识别期由上面
	// 的定案日志一并给出，这里只补之后的进出建筑。
	if (!scene_probe_pending) {
		const bool building_now = sea2_scene == Sea2Scene::Port &&
		                          scene_in_building;
		if (building_now != scene_building_reported) {
			scene_building_reported = building_now;
			// 进出建筑时让 GRAPH 兜底搜索立即有机会跑一次（已记住落点的图
			// 仍只做原地核对）。
			graph_search_signature_valid = false;
			if (!building_now) {
				for (auto& art : graph_arts) {
					art.matched = false;
				}
			}
		}
	}
}

// 顶部日期：连续的 4 个数字，形如 15xx / 16xx。
// 港口把日期画在左上角，海上画在右上角。建筑内也在左上，但内景判定在前，
// 所以不会冲突。
constexpr int DateTopMaxY   = 40;
constexpr int DateLeftMaxX  = 200;
constexpr int DateRightMinX = 440;

bool date_year_visible(const bool right_side)
{
	std::map<uint32_t, uint8_t> digits;
	for (const auto& cell : ascii_cells) {
		digits[(static_cast<uint32_t>(cell.y) << 16) | cell.x] = cell.digit;
	}
	if (digits.empty()) {
		return false;
	}
	const auto digit_at = [&digits](const int px, const int py) {
		const auto it = digits.find((static_cast<uint32_t>(py) << 16) | px);
		return it == digits.end() ? -1 : static_cast<int>(it->second);
	};
	const auto is_digit = [](const int c) { return c >= '0' && c <= '9'; };
	for (const auto& entry : digits) {
		const int x = entry.first & 0xffff;
		const int y = entry.first >> 16;
		// digit 存的是 ASCII 码，'1' = 49。
		if (entry.second != '1' || y > DateTopMaxY) {
			continue;
		}
		if (right_side ? x < DateRightMinX : x > DateLeftMaxX) {
			continue;
		}
		const auto decade = digit_at(x + 8, y);
		if (decade != '5' && decade != '6') {
			continue;
		}
		if (!is_digit(digit_at(x + 16, y)) || !is_digit(digit_at(x + 24, y))) {
			continue;
		}
		return true;
	}
	return false;
}

Sea2Scene classify_scene()
{
	// 主菜单优先用文字判别：它比整屏比对便宜得多，而且不受淡入亮度影响。
	if (main_menu_text_matches()) {
		return Sea2Scene::MainMenu;
	}
	// 酒馆赌博菜单（二十一点 / 骰子）：菜单文字唯一且刚进场景不被遮挡。
	if (gambling_text_matches()) {
		return Sea2Scene::Gambling;
	}
	// 建筑内也把日期画在左上角，所以内景不能抢在港口前面判；建筑内只是
	// 港口的子状态，由 scene_in_building 表示。
	// 日期位置：港口在左上，海上在右上。
	if (date_year_visible(false)) {
		return Sea2Scene::Port;
	}
	if (date_year_visible(true)) {
		return Sea2Scene::Sailing;
	}
	// 新游戏只由六框场景态判定，整屏图不参与。
	if (portrait_scene_active) {
		return Sea2Scene::NewGame;
	}
	return Sea2Scene::Other;
}

} // namespace

// Every file in the folder is one palette of one map: `002.png` is the palette
// the artwork was drawn for, `002_night.png` another time of day of the same map.
// The artwork itself is `assets/hd/PORTMAP/002.png`, the same relative name.
void preload_port_maps()
{
	if (port_maps_loaded) {
		return;
	}
	port_maps_loaded = true;

	const auto dir = assets_original_root / "PORTMAP";
	std::error_code error;
	const auto started = SDL_GetTicks64();

	std::vector<std::string> names = {};
	for (const auto& file : std::filesystem::directory_iterator(dir, error)) {
		names.push_back(file.path().filename().string());
	}
	if (error) {
		return;
	}

	const auto is_png = [](const std::string& name) {
		return name.size() > 4 && name.compare(name.size() - 4, 4, ".png") == 0;
	};

	// The reference palettes first, so the others can be scaled against them.
	for (const auto& name : names) {
		if (name.size() != 7 || !is_png(name)) {
			continue;
		}
		const auto index = port_map_index_of(name);
		if (index >= 0) {
			load_port_map(static_cast<uint32_t>(index), name, true);
		}
	}
	for (const auto& name : names) {
		if (name.size() <= 7 || name[3] != '_' || !is_png(name)) {
			continue;
		}
		const auto index = port_map_index_of(name);
		if (index >= 0) {
			load_port_map(static_cast<uint32_t>(index), name, false);
		}
	}
	// 同一相对路径下存在高清替换图的才加载整图。
	for (const auto& palette : port_map_palette) {
		char name[16] = {};
		std::snprintf(name, sizeof(name), "%03u.png", palette.first);
		if (std::filesystem::is_regular_file(assets_root / "PORTMAP" / name)) {
			load_port_map_art(palette.first);
		}
	}

	LOG_MSG("SEA2HD: Preloaded %zu port map palettes in %llu ms",
	        port_maps.size(),
	        static_cast<unsigned long long>(SDL_GetTicks64() - started));
}

void SEA2_HD_ClearProgram()
{
	sea2_hd_trace_loadseg = 0;
	main_pspseg = 0;
	trace_event_count = 0;
	draw_commands.clear();
	text_cells.clear();
	ascii_cells.clear();
	pending_glyph_record = 0;
	// 建筑内菜单"保高清"掩码随程序状态一起作废。
	keep_mask_count = 0;
	if (hd_enabled) {
		LOG_MSG("SEA2HD: glyph bitmaps indexed %u; text cells %u, misses %u",
		        glyph_index_used,
		        glyph_match_total,
		        glyph_miss_total);
	}
	reset_glyph_index();
	frame_dirty              = true;
	sea2_hd_auto_enter_sent  = false;
	sea2_hd_password_mode    = false;
	// 新进程（MAIN.EXE 刚启动）：第一屏也要识别一次。
	scene_probe_pending      = true;
	scene_probe_stable       = 0;
	scene_before_black       = Sea2Scene::Unknown;
	scene_in_building        = false;
	building_probe_frames    = 0;
	scene_building_reported  = false;
	sea2_scene               = Sea2Scene::Unknown;
}

void SEA2_HD_NotifyProgramExecuted(const uint16_t pspseg, const uint16_t loadseg,
                                   const char* canonical_name)
{
	if ((!trace_enabled && !hd_enabled && !sea2_hd_auto_enter) ||
	    !canonical_name || !iequals(canonical_name, "C:\\MAIN.EXE")) {
		return;
	}

	SEA2_HD_ClearProgram();
	if (!main_entrypoints_match(loadseg)) {
		LOG_MSG("SEA2HD: MAIN.EXE entry signatures do not match; HD disabled");
		return;
	}

	main_pspseg = pspseg;
	sea2_hd_trace_loadseg = loadseg;
	LOG_MSG("SEA2HD: MAIN.EXE matched, PSP=%04X loadseg=%04X", pspseg, loadseg);
	SEA2_HD_VerifyGlyphMap();
	if (hd_enabled) {
		preload_kao64_assets();
		// 港口地图高清暂时停用，连预加载一并跳过（恢复时取消注释）。
		// preload_port_maps();
	}
}

void SEA2_HD_NotifyProgramTerminated(const uint16_t pspseg)
{
	if (pspseg == main_pspseg && sea2_hd_trace_loadseg != 0) {
		LOG_MSG("SEA2HD: MAIN.EXE terminated; HD disabled");
		SEA2_HD_ClearProgram();
	}
}

void SEA2_HD_TraceKaoEntry(const uint16_t ip)
{
	if (hd_enabled && ip == Kao64Entry) {
		record_kao64_command();
	}

	if (hd_enabled && ip == Kao48Entry) {
		static uint32_t kao48_lines = 0;
		if (kao48_lines < 240) {
			++kao48_lines;
		}
	}

	if (!trace_enabled || trace_event_count >= MaxTraceEvents) {
		return;
	}

	const auto event_number = trace_event_count++;
	const auto return_ip = real_readw(SegValue(ss), reg_sp);
	const auto return_cs = real_readw(SegValue(ss), reg_sp + 2);
	LOG_MSG("SEA2HD: event=%u kind=%s caller=%04X:%04X AX=%04X BX=%04X CX=%04X DX=%04X SI=%04X DI=%04X BP=%04X SP=%04X DS=%04X ES=%04X entry48=%04X",
	        event_number,
	        ip == Kao64Entry ? "KAO64" : "KAO48",
	        return_cs,
	        return_ip,
	        reg_ax,
	        reg_bx,
	        reg_cx,
	        reg_dx,
	        reg_si,
	        reg_di,
	        reg_bp,
	        reg_sp,
	        SegValue(ds),
	        SegValue(es),
	        static_cast<uint16_t>(reg_bx + 0x80));
}

// 游戏每次更换场景都会整屏淡出到黑再淡入。黑屏那一刻是唯一可以确定"上一个
// 场景的一切记录都已作废"的时刻：文本格、数字格全部丢掉，上一屏的
// 任何数据都不带进新画面。淡入之后游戏把新画面画出来，数字格按新画面重新
// 登记、重新识别，再照常做高清替换。
void drop_scene_text_state()
{
	// 换场景（黑屏）时建筑内景锁定一并作废，新场景重新识别。
	building_locked_interior = {};
	text_cells.clear();
	ascii_cells.clear();
	// 上一场景的窗口矩形同样作废：新场景的绘制次序从零重新开始。
	cover_rect_count = 0;
	blit_order       = 0;
	window_rect_count = 0;
	window_order      = 0;
	// 建筑内菜单"保高清"掩码同样随场景作废：新场景从头重画。
	keep_mask_count = 0;
	for (auto& candidate : window_candidates) {
		candidate = {};
	}
	vga_write_planes.fill(0);
	vga_write_dirty = false;
	// 场景一起重来，跨批累积的写入也不能带到新场景里。
	vga_write_accum.fill(0);
	vga_write_accum_batches = 0;
	vga_write_accum_still   = 0;
	pointer_trail_head  = 0;
	pointer_trail_count = 0;
	// 新场景没有旧画面的绘制次序概念，遮挡判定全部从头开始。
	frame_base_batch     = 0;
	frame_base_known     = false;
	window_occludes_valid = false;
	window_occludes.fill(0);
}

// 淡出到一半时粗网格的平均亮度就已经很低，可屏幕上还留着没暗完的内容。那时
// 清记录，原本高清的字会当场退回低清，人眼能看到“闪一下掉高清”。所以要逐
// 像素确认整屏真的黑了才动手：此时画面本来就是黑的，清掉什么都不会被看到。
#pragma endregion

// ============================================================================
// 模块 12 · 窗口识别、候选验收与核验
// 写追踪矩形提取、块级帧差、形状约束合并、候选验收、create/touch 登记、
// 样式扫描兜底、逐帧签名核验。窗口识别子系统全部集中在这里。
// ============================================================================
#pragma region Module 12 - Window detection, acceptance and verification
bool screen_is_fully_black(const uint32_t* source, const int source_width,
                           const int source_height)
{
	constexpr uint32_t MaxVisibleChannel = 4;
	for (int y = 0; y < source_height; ++y) {
		const auto* line = source + static_cast<size_t>(y) * source_width;
		for (int x = 0; x < source_width; ++x) {
			const auto color = line[x] & 0x00ffffffu;
			if ((color & 0xff) > MaxVisibleChannel ||
			    ((color >> 8) & 0xff) > MaxVisibleChannel ||
			    ((color >> 16) & 0xff) > MaxVisibleChannel) {
				return false;
			}
		}
	}
	return true;
}

// ===========================================================================
// 窗口识别与生命周期
// ===========================================================================

uint32_t window_color_at(const uint32_t* source, const int source_width,
                         const int source_height, const int x, const int y)
{
	const int cx = std::clamp(x, 0, source_width - 1);
	const int cy = std::clamp(y, 0, source_height - 1);
	return source[static_cast<size_t>(cy) * source_width + cx] & 0x00ffffffu;
}

// 边框采样点沿矩形四条边均匀分布，向内缩 WindowBorderInset 像素，避开填充
// 与外框之间的过渡像素。采样点只落在边框上，内容区（会滚动）不参与。
void window_border_point(const int x, const int y, const int width,
                         const int height, const int index, int& sample_x,
                         int& sample_y)
{
	constexpr int PerSide = WindowBorderSamples / 4;
	const int side  = index / PerSide;
	const int step  = index % PerSide;
	const int left  = x + WindowBorderInset;
	const int right = x + width - 1 - WindowBorderInset;
	const int top   = y + WindowBorderInset;
	const int bottom = y + height - 1 - WindowBorderInset;
	const int denom = std::max(PerSide - 1, 1);
	switch (side) {
	case 0:
		sample_x = left + ((right - left) * step) / denom;
		sample_y = top;
		break;
	case 1:
		sample_x = right;
		sample_y = top + ((bottom - top) * step) / denom;
		break;
	case 2:
		sample_x = right - ((right - left) * step) / denom;
		sample_y = bottom;
		break;
	default:
		sample_x = left;
		sample_y = bottom - ((bottom - top) * step) / denom;
		break;
	}
}

void window_border_point(const WindowRect& window, const int index, int& x,
                         int& y)
{
	window_border_point(window.x, window.y, window.width, window.height, index,
	                    x, y);
}

// 在矩形内部做粗采样，找出占比最大的颜色（对话框的纸色）。文字只占内容区
// 一小部分，所以纸色仍然占绝对多数。
uint32_t window_paper_color(const uint32_t* source, const int source_width,
                            const int source_height, const int x, const int y,
                            const int width, const int height, int& percent)
{
	const int inset = std::max(4, std::min(width, height) / 10);
	const int x0 = x + inset;
	const int y0 = y + inset;
	const int x1 = x + width - inset;
	const int y1 = y + height - inset;
	if (x1 <= x0 || y1 <= y0) {
		percent = 0;
		return 0;
	}
	// 指针是游戏自己画进帧缓冲的，它占住的那一小块不是纸色。统计纸色时
	// 必须排除，否则指针停在窗口上时纸色/占比会被拉偏。
	uint16_t pointer_x = 0;
	uint16_t pointer_y = 0;
	const bool has_pointer = MOUSEDOS_GetCursorPosition(pointer_x, pointer_y);
	struct Entry {
		uint32_t color;
		int count;
	};
	std::array<Entry, 16> entries = {};
	int entry_count = 0;
	int total = 0;
	const int step_x = std::max(1, (x1 - x0) / 48);
	const int step_y = std::max(1, (y1 - y0) / 32);
	for (int sy = y0; sy < y1; sy += step_y) {
		for (int sx = x0; sx < x1; sx += step_x) {
			if (has_pointer &&
			    inside_pointer_box(sx, sy, pointer_x, pointer_y)) {
				continue;
			}
			const auto color = window_color_at(source, source_width,
			                                   source_height, sx, sy);
			++total;
			int found = -1;
			for (int i = 0; i < entry_count; ++i) {
				if (colour_close(entries[i].color, color)) {
					found = i;
					break;
				}
			}
			if (found >= 0) {
				++entries[found].count;
			} else if (entry_count < static_cast<int>(entries.size())) {
				entries[entry_count++] = {color, 1};
			}
		}
	}
	int best = 0;
	for (int i = 1; i < entry_count; ++i) {
		if (entries[i].count > entries[best].count) {
			best = i;
		}
	}
	if (total == 0 || entry_count == 0) {
		percent = 0;
		return 0;
	}
	percent = entries[best].count * 100 / total;
	return entries[best].color;
}

// 统计矩形四条边"与纸色不同"的像素比例，并给出最弱的一条边。对话框四周
// 一定有一圈与纸色不同的边框；纯色面板填充的边就是纸色本身，会被这里刷掉。
void window_ring_stats(const uint32_t* source, const int source_width,
                       const int source_height, const int x, const int y,
                       const int width, const int height, const uint32_t paper,
                       int& foreign_percent, int& weakest_side_percent)
{
	constexpr int SamplesPerSide = 16;
	int total   = 0;
	int foreign = 0;
	weakest_side_percent = 100;
	// 指针压住的采样点取到的是箭头颜色，会让这一条边看起来"没有边框"。
	uint16_t pointer_x = 0;
	uint16_t pointer_y = 0;
	const bool has_pointer = MOUSEDOS_GetCursorPosition(pointer_x, pointer_y);
	const int left   = x + WindowBorderInset;
	const int right  = x + width - 1 - WindowBorderInset;
	const int top    = y + WindowBorderInset;
	const int bottom = y + height - 1 - WindowBorderInset;
	for (int side = 0; side < 4; ++side) {
		int side_total   = 0;
		int side_foreign = 0;
		for (int k = 0; k < SamplesPerSide; ++k) {
			int sx = left;
			int sy = top;
			const int denom = SamplesPerSide - 1;
			switch (side) {
			case 0:
				sx = left + ((right - left) * k) / denom;
				sy = top;
				break;
			case 1:
				sx = right;
				sy = top + ((bottom - top) * k) / denom;
				break;
			case 2:
				sx = right - ((right - left) * k) / denom;
				sy = bottom;
				break;
			default:
				sx = left;
				sy = bottom - ((bottom - top) * k) / denom;
				break;
			}
			if (has_pointer &&
			    inside_pointer_box(sx, sy, pointer_x, pointer_y)) {
				continue;
			}
			const auto color = window_color_at(source, source_width,
			                                   source_height, sx, sy);
			++side_total;
			++total;
			if (!colour_close(color, paper)) {
				++side_foreign;
				++foreign;
			}
		}
		const int percent = side_total ? side_foreign * 100 / side_total : 0;
		weakest_side_percent = std::min(weakest_side_percent, percent);
	}
	foreign_percent = total ? foreign * 100 / total : 0;
}

void window_merge_candidate(const int x0, const int y0, const int x1,
                            const int y1,
                            const WindowBlockMask* block_mask = nullptr)
{
	// 本次要并入的掩码。写追踪 / 样式扫描只给矩形，按格子填满；帧差给
	// 真实的变化块集合，保留 L 形，避免包围盒空洞被当成重叠。
	WindowBlockMask incoming;
	if (block_mask != nullptr) {
		incoming = *block_mask;
	} else {
		window_mask_fill_rect(incoming, x0, y0, x1, y1);
	}
	// 两块矩形合并是否合理。真正的窗口分多批画完时，各碎片要么同宽
	// 纵向拼接（x 范围几乎一致），要么同高横向拼接（y 范围几乎一致）。
	// 若两块在两个方向上都明显撑大，或小矩形几乎整个落在大矩形里且
	// 尺寸悬殊，多半是把对话框和它背后的面板粘成一块：并集会把恢复区
	// 扩大到面板本身，主界面跟着退回原图。这种情形保留为两个候选，
	// 让它们各自验收，恢复阶段再按"是否真的压在框体上"逐块决定。
	const auto merge_shape_ok = [](const int ax0, const int ay0, const int ax1,
	                               const int ay1, const int bx0, const int by0,
	                               const int bx1, const int by1) {
		const int aw = ax1 - ax0 + 1;
		const int ah = ay1 - ay0 + 1;
		const int bw = bx1 - bx0 + 1;
		const int bh = by1 - by0 + 1;
		const int uw = std::max(ax1, bx1) - std::min(ax0, bx0) + 1;
		const int uh = std::max(ay1, by1) - std::min(ay0, by0) + 1;
		// 两个方向都被明显撑大：不是同一扇窗的碎片。
		const int grow_x = uw - std::max(aw, bw);
		const int grow_y = uh - std::max(ah, bh);
		if (grow_x > std::max(8, std::max(aw, bw) / 4) &&
		    grow_y > std::max(8, std::max(ah, bh) / 4)) {
			return false;
		}
		// 小矩形几乎完全落在大矩形内部、且两个维度都悬殊：对话框被吞。
		const int ix0 = std::max(ax0, bx0);
		const int iy0 = std::max(ay0, by0);
		const int ix1 = std::min(ax1, bx1);
		const int iy1 = std::min(ay1, by1);
		const int inter =
		        (ix1 >= ix0 && iy1 >= iy0)
		                ? (ix1 - ix0 + 1) * (iy1 - iy0 + 1)
		                : 0;
		const int small_area = std::min(aw * ah, bw * bh);
		if (small_area > 0 && inter * 20 >= small_area * 17) {
			const int big_w = std::max(aw, bw);
			const int big_h = std::max(ah, bh);
			if (big_w * 2 >= std::min(aw, bw) * 3 &&
			    big_h * 2 >= std::min(ah, bh) * 3) {
				return false;
			}
		}
		// 合并后不能变成整屏框体，否则候选会糊成一大块。
		if (uw * 100 >= VgaWidth * WindowMaxScreenPercent &&
		    uh * 100 >= VgaHeight * WindowMaxScreenPercent) {
			return false;
		}
		return true;
	};
	for (auto& candidate : window_candidates) {
		if (!candidate.used) {
			continue;
		}
		if (x0 <= candidate.x1 && x1 >= candidate.x0 && y0 <= candidate.y1 &&
		    y1 >= candidate.y0) {
			// 形状上不像同一扇窗：跳过去找下一个可合并的候选，
			// 找不到就作为新候选单独验收。
			if (!merge_shape_ok(candidate.x0, candidate.y0, candidate.x1,
			                    candidate.y1, x0, y0, x1, y1)) {
				continue;
			}
			// 包围盒相交还要看"真实格子"：L 形 / 分叉候选的包围盒里可能
			// 一大片是空的，另一块落进空洞只说明矩形相交，不是同一扇窗。
			const int ix0 = std::max(candidate.x0, x0);
			const int iy0 = std::max(candidate.y0, y0);
			const int ix1 = std::min(candidate.x1, x1);
			const int iy1 = std::min(candidate.y1, y1);
			if (window_mask_count_in_rect(candidate.mask, ix0, iy0, ix1,
			                              iy1) == 0 ||
			    window_mask_count_in_rect(incoming, ix0, iy0, ix1, iy1) ==
			            0) {
				sea2_trace_event("MERGE hole %d,%d %dx%d", x0, y0,
				                 x1 - x0 + 1, y1 - y0 + 1);
				continue;
			}
			// 块级 IoU：尺寸悬殊又重合很少，说明小候选只是贴在大候选
			// 一角（对话框粘在面板上），不能并。尺寸相近时不卡 IoU——
			// 同一扇窗分两批画成的两半本来就只有一条边重合。
			int inter = 0;
			int uni   = 0;
			window_mask_overlap(candidate.mask, incoming, inter, uni);
			const int iou      = uni ? inter * 100 / uni : 0;
			const int a_blocks = candidate.mask.count();
			const int b_blocks = incoming.count();
			const int larger   = std::max(a_blocks, b_blocks);
			const int smaller  = std::min(a_blocks, b_blocks);
			if (smaller > 0 && larger >= smaller * 2 &&
			    iou < WindowMergeIouMinPercent) {
				sea2_trace_event("MERGE iou=%d %d,%d %dx%d", iou, x0, y0,
				                 x1 - x0 + 1, y1 - y0 + 1);
				continue;
			}
			const int nx0 = std::min(candidate.x0, x0);
			const int ny0 = std::min(candidate.y0, y0);
			const int nx1 = std::max(candidate.x1, x1);
			const int ny1 = std::max(candidate.y1, y1);
			// 矩形只要还在长大，就说明界面还在展开：重新开始计稳定帧数。
			// 同尺寸的重复绘制（文字、指针）不算变化。
			if (nx0 != candidate.x0 || ny0 != candidate.y0 ||
			    nx1 != candidate.x1 || ny1 != candidate.y1) {
				candidate.resized       = 1;
				candidate.stable_frames = 0;
				// 矩形还在长大说明画面尚未定型，之前失败的验收很可能只是
				// 拍到了中间态；重置重试计数，给后面的画面新的机会。
				candidate.reject_count = 0;
			}
			candidate.x0 = nx0;
			candidate.y0 = ny0;
			candidate.x1 = nx1;
			candidate.y1 = ny1;
			candidate.mask.merge(incoming);
			// 同一扇窗口可能分几帧画完：取最早的绘制次序与批次，窗口内的
			// 文字只要是在填充之后 blit 的，order 就一定比它大。
			candidate.order = std::min(candidate.order, vga_write_order);
			candidate.batch = std::min(candidate.batch, vga_write_batch);
			return;
		}
	}
	for (auto& candidate : window_candidates) {
		if (!candidate.used) {
			candidate    = {};
			candidate.used = true;
			candidate.x0 = x0;
			candidate.y0 = y0;
			candidate.x1 = x1;
			candidate.y1 = y1;
			candidate.mask = incoming;
			candidate.order = vga_write_order;
			candidate.batch = vga_write_batch;
			return;
		}
	}
	// 候选表满了：丢掉最老的那个。
	size_t oldest = 0;
	for (size_t i = 1; i < MaxWindowCandidates; ++i) {
		if (window_candidates[i].age > window_candidates[oldest].age) {
			oldest = i;
		}
	}
	auto& candidate = window_candidates[oldest];
	candidate       = {};
	candidate.used  = true;
	candidate.x0    = x0;
	candidate.y0    = y0;
	candidate.x1    = x1;
	candidate.y1    = y1;
	candidate.mask  = incoming;
	candidate.order = vga_write_order;
	candidate.batch = vga_write_batch;
}

// 把累积的写入位图切成"同宽、连续多行"的矩形。只有一行的填充（文字行）会
// 因为高度不足被丢掉。
WindowAccept window_finalize_candidate(const WindowCandidate& candidate,
                                       const uint32_t* source,
                                       const int source_width,
                                       const int source_height);

int window_extract_write_rects(const uint8_t* planes, const uint32_t* source,
                               const int source_width,
                               const int source_height)
{
	struct Span {
		int x0;
		int x1;
		int y0;
		int y1;
	};
	const auto& wp = window_profile_active();
	std::array<Span, 32> open = {};
	size_t open_count = 0;
	int extracted     = 0;

	// 只由上下两条长横线围成的"空心"矩形：对话框纸面若与下面的面板同色，
	// 游戏不会再整块刷一遍纸，累积图里只有上/下边框是整行全平面写入，中间
	// 没有可连成片的行，窗口识别会从起点失败，面板高清就透进对话框。把被
	// 尺寸门槛刷掉的横线（多半就是边框）记下来，等对面那条横线出现时再合成
	// 一个矩形候选。相邻列表行的分隔线偶发配对也会被后面的纸色/边框判定刷掉。
	std::array<Span, 48> border_spans = {};
	size_t border_span_count = 0;

	// 返回 true 表示这根 span 太小、没有成为候选（可能是空心窗口的一条边框）。
	const auto close_span = [&](const Span& span) -> bool {
		const int px0 = span.x0 * 8;
		const int px1 = (span.x1 + 1) * 8 - 1;
		const int py0 = span.y0;
		const int py1 = span.y1;
		const int sw  = px1 - px0 + 1;
		const int sh  = py1 - py0 + 1;
		if (sw >= wp.min_width && sh >= wp.min_height) {
			++extracted;
			window_merge_candidate(px0, py0, px1, py1);
			return false;
		}
		return true;
	};
	const auto remember_border = [&](const Span& span) {
		if (border_span_count < border_spans.size()) {
			border_spans[border_span_count++] = span;
		}
	};
	// 当前这行横线若能与之前记下的某条横线配成上下边框，就补出一个矩形候选。
	const auto try_hollow_border = [&](const Span& run) -> bool {
		const int rw = run.x1 - run.x0 + 1;
		if (rw * 8 < wp.min_width) {
			return false;
		}
		for (size_t i = 0; i < border_span_count; ++i) {
			const auto& top = border_spans[i];
			const int tw    = top.x1 - top.x0 + 1;
			if (tw * 8 < wp.min_width) {
				continue;
			}
			const int gap = run.y0 - top.y1;
			if (gap < wp.min_height || gap > 420) {
				continue;
			}
			if (std::abs(rw - tw) > WindowSpanWidthSlackBytes) {
				continue;
			}
			const int overlap =
			        std::min(run.x1, top.x1) - std::max(run.x0, top.x0) + 1;
			if (overlap <= 0 ||
			    overlap * 100 < std::min(rw, tw) * WindowSpanOverlapPercent) {
				continue;
			}
			const int px0 = std::min(run.x0, top.x0) * 8;
			const int px1 = (std::max(run.x1, top.x1) + 1) * 8 - 1;
			++extracted;
			window_merge_candidate(px0, top.y0, px1, run.y1);
			// 用过就作废，避免同一对边框反复生成候选。
			border_spans[i] = border_spans[--border_span_count];
			return true;
		}
		return false;
	};

	for (int row = 0; row < WindowWriteRows; ++row) {
		struct Run {
			int x0;
			int x1;
		};
		std::array<Run, 16> runs = {};
		size_t run_count = 0;
		const int base = row * WindowWriteColumns;
		int col = 0;
		while (col < WindowWriteColumns) {
			if (planes[base + col] != 0x0f) {
				++col;
				continue;
			}
			const int start = col;
			while (col < WindowWriteColumns &&
			       planes[base + col] == 0x0f) {
				++col;
			}
			if (col - start >= WindowFillRunBytes && run_count < runs.size()) {
				runs[run_count++] = {start, col - 1};
			}
		}

		std::array<Span, 32> next = {};
		size_t next_count = 0;
		std::array<bool, 16> used = {};
		for (size_t i = 0; i < open_count; ++i) {
			bool extended = false;
			for (size_t j = 0; j < run_count; ++j) {
				if (used[j]) {
					continue;
				}
				const int run_width  = runs[j].x1 - runs[j].x0 + 1;
				const int span_width = open[i].x1 - open[i].x0 + 1;
				const int overlap =
				        std::min(runs[j].x1, open[i].x1) -
				        std::max(runs[j].x0, open[i].x0) + 1;
				// 宽度相近（边框行）且大部分重叠才接续；整屏重绘那种整行
				// 填充比窗口宽得多，不会被吸进来。
				const bool same_run =
				        runs[j].x0 == open[i].x0 && runs[j].x1 == open[i].x1;
				const bool same_edge =
				        std::abs(run_width - span_width) <=
				                WindowSpanWidthSlackBytes &&
				        overlap > 0 &&
				        overlap * 100 >=
				                run_width * WindowSpanOverlapPercent;
				if (!same_run && !same_edge) {
					continue;
				}
				used[j] = true;
				// 取并集：上边框 / 下边框那一行可能比填充行更宽。
				open[i].x0 = std::min(open[i].x0, runs[j].x0);
				open[i].x1 = std::max(open[i].x1, runs[j].x1);
				open[i].y1 = row;
				next[next_count++] = open[i];
				extended = true;
				break;
			}
			if (!extended) {
				if (close_span(open[i])) {
					remember_border(open[i]);
				}
			}
		}
		for (size_t j = 0; j < run_count; ++j) {
			if (used[j]) {
				continue;
			}
			const Span run = {runs[j].x0, runs[j].x1, row, row};
			// 这根横线也许正是某块"空心"窗口的下边框：与之前记下的上边框
			// 配对，直接把整块矩形补成候选。
			if (try_hollow_border(run)) {
				continue;
			}
			if (next_count < next.size()) {
				next[next_count++] = run;
			}
		}
		open       = next;
		open_count = next_count;
	}
	for (size_t i = 0; i < open_count; ++i) {
		if (close_span(open[i])) {
			remember_border(open[i]);
		}
	}

	// ---- 竖向边框：四条边围成一个窗口 ----
	// 上面的水平扫描只认整行填充，左右两条竖边每行只有 1~2 字节，永远
	// 凑不出 6 字节的水平 run；纸面又与相邻面板同色时，整行填充会连成
	// 一片，把对话框和面板并成一个过宽的矩形。这里逐列扫描，把连续多行
	// 都是整平面写入的列段找出来当竖边，再让左右两条竖边配对，最后要求
	// 上下也有横线把它们连起来——四条边围出的矩形才是窗口。
	struct VSpan {
		int col;
		int row0;
		int row1;
	};
	constexpr int VerticalRunMinRows = 32;
	std::array<VSpan, 96> vspans      = {};
	size_t vspan_count                = 0;
	const auto written_at             = [&](const int col, const int row) {
        if (col < 0 || col >= WindowWriteColumns || row < 0 ||
            row >= WindowWriteRows) {
            return false;
        }
        return planes[row * WindowWriteColumns + col] == 0x0f;
	};
	for (int col = 0; col < WindowWriteColumns; ++col) {
		int row = 0;
		while (row < WindowWriteRows) {
			if (!written_at(col, row)) {
				++row;
				continue;
			}
			const int start = row;
			while (row < WindowWriteRows && written_at(col, row)) {
				++row;
			}
			if (row - start < VerticalRunMinRows ||
			    vspan_count >= vspans.size()) {
				continue;
			}
			// 纸面内部的列左右邻列也整段被写过，它不是边框。按整段统计，
			// 只有两侧都超过八成行被写才跳过；贴面板的那条右边框往往只有
			// 一侧被整段覆盖，这样能留下来配对。
			const int span_rows = row - start;
			int left_written    = 0;
			int right_written   = 0;
			for (int r = start; r < row; ++r) {
				left_written += written_at(col - 1, r) ? 1 : 0;
				right_written += written_at(col + 1, r) ? 1 : 0;
			}
			if (left_written * 5 >= span_rows * 4 &&
			    right_written * 5 >= span_rows * 4) {
				continue;
			}
			vspans[vspan_count++] = {col, start, row - 1};
		}
	}
	// 一行在 [c0, c1] 范围内至少三分之一被写过，才算上下横线把它们连起来。
	const auto row_bridges = [&](const int row, const int c0, const int c1) {
		if (row < 0 || row >= WindowWriteRows || c1 <= c0) {
			return false;
		}
		int written = 0;
		for (int c = c0; c <= c1; ++c) {
			if (written_at(c, row)) {
				++written;
			}
		}
		return written * 3 >= c1 - c0 + 1;
	};
	for (size_t i = 0; i < vspan_count; ++i) {
		for (size_t j = i + 1; j < vspan_count; ++j) {
			const auto& left  = vspans[i];
			const auto& right = vspans[j];
			if (right.col <= left.col) {
				continue;
			}
			const int px0   = left.col * 8;
			const int px1   = (right.col + 1) * 8 - 1;
			const int width = px1 - px0 + 1;
			if (width < wp.min_width) {
				continue;
			}
			const int top    = std::max(left.row0, right.row0);
			const int bottom = std::min(left.row1, right.row1);
			const int height = bottom - top + 1;
			if (height < wp.min_height) {
				continue;
			}
			// 两条竖边高度要基本一致，否则多半是两段无关的图。
			const int h_left  = left.row1 - left.row0 + 1;
			const int h_right = right.row1 - right.row0 + 1;
			if (std::abs(h_left - h_right) * 10 >
			    std::max(h_left, h_right)) {
				continue;
			}
			// 上下横线都要存在，四条边才闭合。允许横线落在竖线端点外一行。
			const bool top_edge = row_bridges(top, left.col, right.col) ||
			                      row_bridges(top - 1, left.col, right.col);
			const bool bottom_edge =
			        row_bridges(bottom, left.col, right.col) ||
			        row_bridges(bottom + 1, left.col, right.col);
			if (!top_edge || !bottom_edge) {
				continue;
			}
			// 整屏框体重绘不在这里当窗口，交给 finalize 的整屏判定。
			if (width * 100 >= VgaWidth * WindowMaxScreenPercent &&
			    height * 100 >= VgaHeight * WindowMaxScreenPercent) {
				continue;
			}
			++extracted;
			// 竖边围出的矩形直接验收，不再参与 AABB 合并：否则它会和
			// 水平扫描出的内景/面板并成一个大矩形，被整屏框体判定吞掉。
			WindowCandidate direct = {};
			direct.x0    = px0;
			direct.y0    = top;
			direct.x1    = px1;
			direct.y1    = bottom;
			// 掩码必须填：否则形状匹配拿到空掩码，IoU 恒为 0，这条判据
			// 对竖边矩形完全失效。
			window_mask_fill_rect(direct.mask, px0, top, px1, bottom);
			direct.order = vga_write_order;
			direct.batch = vga_write_batch;
			direct.used  = true;
			window_finalize_candidate(direct, source, source_width,
			                          source_height);
		}
	}
	return extracted;
}

void window_register(const int x, const int y, const int width,
                     const int height, const uint32_t paper,
                     const uint32_t order, const uint32_t batch,
                     const uint32_t* source, const int source_width,
                     const int source_height)
{
	// 窗口进出会让上一帧的遮挡判定缓存失真，直接作废。
	overlay_signature_valid = false;
	WindowRect* target = nullptr;
	for (size_t i = 0; i < window_rect_count; ++i) {
		auto& window = window_rects[i];
		const int ix0 = std::max(x, window.x);
		const int iy0 = std::max(y, window.y);
		const int ix1 = std::min(x + width, window.x + window.width);
		const int iy1 = std::min(y + height, window.y + window.height);
		if (ix1 <= ix0 || iy1 <= iy0) {
			continue;
		}
		const int intersection = (ix1 - ix0) * (iy1 - iy0);
		if (intersection * 10 >= width * height * 7) {
			target = &window;
			break;
		}
	}
	const bool existing = (target != nullptr);
	if (!target) {
		if (window_rect_count < MaxWindows) {
			target = &window_rects[window_rect_count++];
		} else {
			// 表满了：替换最早登记的窗口。
			size_t oldest = 0;
			for (size_t i = 1; i < window_rect_count; ++i) {
				if (window_rects[i].order < window_rects[oldest].order) {
					oldest = i;
				}
			}
			target = &window_rects[oldest];
		}
	}
	// 同一扇窗口被再次识别（矩形基本没变）：只刷新绘制次序，不再重采
	// 签名、也不清零失配计数。以前每次登记都拿当前帧重采签名，
	// window_verify 就等于"拿当前帧和当前帧比"，被误登记的窗口永远
	// 不会消失。这里把"首次创建 / 矩形明显变化"与"原样重复登记"分开，
	// 后者交给 window_verify 用原有签名持续核对，真的关了才会被丢弃。
	if (existing && std::abs(target->x - x) <= 2 &&
	    std::abs(target->y - y) <= 2 &&
	    std::abs(target->width - width) <= 4 &&
	    std::abs(target->height - height) <= 4) {
		target->order = std::min(target->order, order);
		target->batch = std::min(target->batch, batch);
		sea2_trace_event("REGISTER touch %d,%d %dx%d order=%u", x, y, width,
		                 height, order);
		return;
	}
	target->x       = x;
	target->y       = y;
	target->width   = width;
	target->height  = height;
	target->paper   = paper;
	// 用的是这批填充发生时的绘制次序，而不是"检测到它的时刻"：这样窗口
	// 之后 blit 的文字/数字 order 更大（在窗口之上），之前画的则更小。
	target->order   = order;
	target->batch   = batch;
	// 只有新建窗口才清零失配计数。矩形小幅抖动（resize）不清零，否则
	// 误登记的块每帧重采签名，window_verify 永远删不掉它。
	if (!existing) {
		target->lost_frames = 0;
		target->shape_failed = false;
	}
	target->hidden_frames = 0;
	sea2_trace_event("REGISTER %s %d,%d %dx%d order=%u batch=%u",
	                 existing ? "resize" : "create", x, y, width, height,
	                 order, batch);
	uint16_t pointer_x = 0;
	uint16_t pointer_y = 0;
	const bool has_pointer = MOUSEDOS_GetCursorPosition(pointer_x, pointer_y);
	for (int i = 0; i < WindowBorderSamples; ++i) {
		int sx = 0;
		int sy = 0;
		window_border_point(*target, i, sx, sy);
		// 指针压住的采样点取到的是箭头，不能进签名：指针移开后再拿它
		// 比对必然不符，窗口会被误判成"已经消失"。
		if (has_pointer && inside_pointer_box(sx, sy, pointer_x, pointer_y)) {
			target->signature[i]       = 0;
			target->signature_known[i] = 0;
			continue;
		}
		target->signature[i] = window_color_at(source, source_width,
		                                       source_height, sx, sy);
		target->signature_known[i] = 1;
	}
	target->signature_valid = true;
}

// 形状匹配（块级）：逐 8x8 块比对"像素与右 / 下邻居是否相等"的关系位，
// 不看具体颜色。海水的波光、淡入淡出只改颜色，关系位不变；真正覆盖上去
// 的对话框会带来新的文字 / 边框结构。每块统计后得到"仍然像底图"的块集合，
// 再与候选自己的覆盖掩码算 IoU：候选大部分块都还像底图，就判定它是底图。
bool window_shape_matches_reference(const WindowCandidate& candidate,
                                    const uint32_t* source,
                                    const int source_width,
                                    const int source_height)
{
	const auto& wp    = window_profile_active();
	const int x_begin = std::max(candidate.x0, 0);
	const int y_begin = std::max(candidate.y0, 0);
	const int x_end   = std::min(candidate.x1 + 1, source_width - 1);
	const int y_end   = std::min(candidate.y1 + 1, source_height - 1);
	if (x_end <= x_begin || y_end <= y_begin) {
		return false;
	}
	int samples    = 0;
	int structured = 0;
	WindowBlockMask background;
	const int bx0 = x_begin / FrameDiffBlock;
	const int bx1 = x_end / FrameDiffBlock;
	const int by0 = y_begin / FrameDiffBlock;
	const int by1 = y_end / FrameDiffBlock;
	for (int by = by0; by <= by1; ++by) {
		for (int bx = bx0; bx <= bx1; ++bx) {
			const int sy_begin = std::max(by * FrameDiffBlock, y_begin);
			const int sy_end   = std::min((by + 1) * FrameDiffBlock, y_end);
			const int sx_begin = std::max(bx * FrameDiffBlock, x_begin);
			const int sx_end   = std::min((bx + 1) * FrameDiffBlock, x_end);
			int block_samples    = 0;
			int block_matches    = 0;
			int block_structured = 0;
			for (int sy = sy_begin; sy < sy_end; sy += 2) {
				const auto* src =
				        source + static_cast<size_t>(sy) * source_width;
				const auto* src_down =
				        source + static_cast<size_t>(sy + 1) * source_width;
				const auto* ref = &frame_reference_low[
				        static_cast<size_t>(sy) * VgaWidth];
				const auto* ref_down = &frame_reference_low[
				        static_cast<size_t>(sy + 1) * VgaWidth];
				const auto* valid = &frame_reference_valid[
				        static_cast<size_t>(sy) * VgaWidth];
				const auto* valid_down = &frame_reference_valid[
				        static_cast<size_t>(sy + 1) * VgaWidth];
				for (int sx = sx_begin; sx < sx_end; sx += 2) {
					if (sx + 1 >= source_width) {
						break;
					}
					if (valid[sx] == 0 || valid[sx + 1] == 0 ||
					    valid_down[sx] == 0) {
						continue;
					}
					const uint32_t s0 = src[sx] & 0x00ffffffu;
					const bool src_h  = s0 == (src[sx + 1] & 0x00ffffffu);
					const bool src_v  = s0 == (src_down[sx] & 0x00ffffffu);
					const uint32_t r0 = ref[sx] & 0x00ffffffu;
					const bool ref_h  = r0 == (ref[sx + 1] & 0x00ffffffu);
					const bool ref_v  = r0 == (ref_down[sx] & 0x00ffffffu);
					++block_samples;
					if (!ref_h || !ref_v) {
						++block_structured;
					}
					if (src_h == ref_h && src_v == ref_v) {
						++block_matches;
					}
				}
			}
			samples += block_samples;
			structured += block_structured;
			// 采样点太少的块（落在候选边缘）不参与判定。
			if (block_samples < 4) {
				continue;
			}
			// 底图这块几乎没有结构时，关系位区分不了底图和窗口。
			if (block_structured * 100 < block_samples * 25) {
				continue;
			}
			if (block_matches * 100 >=
			    block_samples * WindowShapeBlockMatchPercent) {
				background.set(by * FrameDiffCols + bx);
			}
		}
	}
	// 样本太少，或参考本身几乎没有结构（大片纯色）时关系位无法区分
	// 底图和窗口，保守起见不启用这条判据。
	if (samples < 256 || structured * 100 < samples * 5) {
		return false;
	}
	int inter = 0;
	int uni   = 0;
	window_mask_overlap(candidate.mask, background, inter, uni);
	const int iou = uni ? inter * 100 / uni : 0;
	sea2_trace_event("SHAPE %d,%d %dx%d iou=%d bg=%d/%d", candidate.x0,
	                 candidate.y0, candidate.x1 - candidate.x0 + 1,
	                 candidate.y1 - candidate.y0 + 1, iou,
	                 background.count(), candidate.mask.count());
	// 宽扁矩形的形状分更容易被装饰纹理凑出来，门槛相应提高。
	const int width = candidate.x1 - candidate.x0 + 1;
	const int iou_min =
	        width > 260 ? wp.shape_iou_min_percent + wp.shape_iou_wide_extra
	                    : wp.shape_iou_min_percent;
	return iou >= iou_min;
}

// 形状结构像素：半径 2 内出现不同颜色（雕刻纹约 2px 交替，纸面/纯色块没有）。
// 只比较"是否相等"，不依赖绝对 RGB，淡入淡出不会改变结果。
static bool source_shape_structured(const uint32_t* source,
                                    const int source_width,
                                    const int source_height, const int x,
                                    const int y)
{
	const auto color_at = [&](const int px, const int py) -> uint32_t {
		return source[static_cast<size_t>(py) * source_width + px] & 0x00ffffffu;
	};
	const uint32_t c = color_at(x, y);
	// 雕刻边框是 1~3px 细条纹，逐像素只在 1~3 像素内看是否有异色。
	// 取到 4 会把文字周围 4px 都染成"结构"，导致面板文字块冒充边框。
	const int offsets[3] = {1, 2, 3};
	for (int k = 0; k < 3; ++k) {
		const int d = offsets[k];
		if (x + d < source_width && color_at(x + d, y) != c) {
			return true;
		}
		if (x >= d && color_at(x - d, y) != c) {
			return true;
		}
		if (y + d < source_height && color_at(x, y + d) != c) {
			return true;
		}
		if (y >= d && color_at(x, y - d) != c) {
			return true;
		}
	}
	return false;
}

static bool style_paper_like(const uint32_t c);

// 窗口四周必须被连续雕刻边框（形状结构像素）完整包住。按四条边逐位置检查
// 整条边是否都有边框结构（不是统计内部像素比例）：缺边/只有零散文字笔画的
// 面板碎片一定过不了，而真实菜单四边雕刻纹完整连续。
static bool window_border_shape_ok(const uint32_t* source,
                                   const int source_width,
                                   const int source_height, const int rx,
                                   const int ry, const int rw, const int rh,
                                   const int band, const int side_min_percent)
{
	const int x0 = std::max(0, rx);
	const int y0 = std::max(0, ry);
	const int x1 = std::min(source_width, rx + rw);
	const int y1 = std::min(source_height, ry + rh);
	const int w  = x1 - x0;
	const int h  = y1 - y0;
	if (w <= 0 || h <= 0 || band <= 0) {
		return false;
	}
	const int depth = std::min(band, std::min(w, h));
	int side_pixels[4] = {};
	int side_struct_px[4] = {};
	int side_pos_struct[4] = {};
	const int side_len[4] = {w, w, h, h};
	for (int y = y0; y < y1; ++y) {
		for (int x = x0; x < x1; ++x) {
			const bool in_top    = y < y0 + depth;
			const bool in_bottom = y >= y1 - depth;
			const bool in_left   = x < x0 + depth;
			const bool in_right  = x >= x1 - depth;
			if (!in_top && !in_bottom && !in_left && !in_right) {
				continue;
			}
			const bool st = source_shape_structured(
			        source, source_width, source_height, x, y);
			const int sides[4] = {in_top ? 0 : -1, in_bottom ? 1 : -1,
			                      in_left ? 2 : -1, in_right ? 3 : -1};
			for (int k = 0; k < 4; ++k) {
				if (sides[k] < 0) {
					continue;
				}
				++side_pixels[sides[k]];
				if (st) {
					++side_struct_px[sides[k]];
				}
			}
		}
	}
	for (int x = x0; x < x1; ++x) {
		for (int y = y0; y < y0 + depth; ++y) {
			if (source_shape_structured(source, source_width, source_height,
			                            x, y)) {
				++side_pos_struct[0];
				break;
			}
		}
		for (int y = y1 - depth; y < y1; ++y) {
			if (source_shape_structured(source, source_width, source_height,
			                            x, y)) {
				++side_pos_struct[1];
				break;
			}
		}
	}
	for (int y = y0; y < y1; ++y) {
		for (int x = x0; x < x0 + depth; ++x) {
			if (source_shape_structured(source, source_width, source_height,
			                            x, y)) {
				++side_pos_struct[2];
				break;
			}
		}
		for (int x = x1 - depth; x < x1; ++x) {
			if (source_shape_structured(source, source_width, source_height,
			                            x, y)) {
				++side_pos_struct[3];
				break;
			}
		}
	}
	for (int k = 0; k < 4; ++k) {
		// 真边框：该边整条带内几乎每个像素都有细纹理，且每个位置都被纹理覆盖；
		// 面板文字/纯色块即使有零散笔画，也达不到高像素占比。
		if (side_pixels[k] == 0 ||
		    side_struct_px[k] * 100 < side_pixels[k] * side_min_percent) {
			return false;
		}
		if (side_pos_struct[k] * 100 < side_len[k] * side_min_percent) {
			return false;
		}
	}
	// 结构像素密度高只说明“这块很花”，面板里的文字/图画同样满足。真正
	// 的雕刻边框每条边都是贯穿整条边的实心细条纹带：带内至少有两条线
	// 各自以单一主色占 ≥60%、相邻同色 ≥45%，且这些线的主色不止一种
	// （黑/橙/青/棕等多色条纹）。面板碎片、局部纸面、被文字围住的空白块
	// 拿不出这样的多色实心条纹带，借此把建筑内二层界面频繁重画的右侧
	// 面板区域与真正的弹出窗口区分开。
	const auto stripe_line_dom = [&](const uint32_t* p, const int step,
	                                 const int len, uint32_t* dom_out) -> bool {
		if (len < 2) {
			return false;
		}
		uint32_t colors[8] = {};
		int counts[8]      = {};
		int n              = 0;
		int solid          = 0;
		uint32_t prev      = 0;
		for (int i = 0; i < len; ++i) {
			const uint32_t c = p[static_cast<size_t>(i) * step] & 0x00ffffffu;
			if (i > 0 && c == prev) {
				++solid;
			}
			prev = c;
			int k = 0;
			for (; k < n; ++k) {
				if (colors[k] == c) {
					++counts[k];
					break;
				}
			}
			if (k == n && n < 8) {
				colors[n] = c;
				counts[n] = 1;
				++n;
			}
		}
		int best     = 0;
		uint32_t dom = 0;
		for (int k = 0; k < n; ++k) {
			if (counts[k] > best) {
				best = counts[k];
				dom  = colors[k];
			}
		}
		if (best * 100 < len * 60 || solid * 100 < (len - 1) * 45 ||
		    style_paper_like(dom)) {
			return false;
		}
		*dom_out = dom;
		return true;
	};
	const auto side_has_stripes = [&](const int side_index) -> bool {
		const bool horizontal = side_index < 2;
		const bool low_side   = (side_index == 0 || side_index == 2);
		uint32_t doms[8]      = {};
		int distinct          = 0;
		int matching          = 0;
		if (horizontal) {
			const int ya = low_side ? y0 : y1 - depth;
			const int yb = low_side ? y0 + depth : y1;
			for (int y = ya; y < yb; ++y) {
				const uint32_t* p =
				        source + static_cast<size_t>(y) * source_width + x0;
				uint32_t dom = 0;
				if (!stripe_line_dom(p, 1, w, &dom)) {
					continue;
				}
				++matching;
				bool seen = false;
				for (int d = 0; d < distinct; ++d) {
					if (doms[d] == dom) {
						seen = true;
						break;
					}
				}
				if (!seen && distinct < 8) {
					doms[distinct++] = dom;
				}
			}
		} else {
			const int xa = low_side ? x0 : x1 - depth;
			const int xb = low_side ? x0 + depth : x1;
			for (int x = xa; x < xb; ++x) {
				const uint32_t* p =
				        source + static_cast<size_t>(y0) * source_width + x;
				uint32_t dom = 0;
				if (!stripe_line_dom(p, source_width, h, &dom)) {
					continue;
				}
				++matching;
				bool seen = false;
				for (int d = 0; d < distinct; ++d) {
					if (doms[d] == dom) {
						seen = true;
						break;
					}
				}
				if (!seen && distinct < 8) {
					doms[distinct++] = dom;
				}
			}
		}
		return matching >= 2 && distinct >= 2;
	};
	for (int k = 0; k < 4; ++k) {
		if (!side_has_stripes(k)) {
			return false;
		}
	}
	return true;
}

WindowAccept window_finalize_candidate(const WindowCandidate& candidate,
                                       const uint32_t* source,
                                       const int source_width,
                                       const int source_height)
{
	int x = candidate.x0;
	int y = candidate.y0;
	int width  = candidate.x1 - candidate.x0 + 1;
	int height = candidate.y1 - candidate.y0 + 1;
	const auto& wp = window_profile_active();
	// 场景淡入淡出/场景探测期间整屏颜色被整体缩放、底图参考可能尚未切换，
	// 港口右侧面板会暂时看起来像空白带框窗口；建筑内候选等进入稳定 Port
	// 场景且淡入结束后再验收。
	if (wp.border_ring_side_min_percent > 0 &&
	    (screen_fading || sea2_scene != Sea2Scene::Port)) {
		return WindowAccept::Retry;
	}
	// 写追踪只能按 8 像素 planar 格子切矩形，且要求整字节四平面都写过：真窗口
	// 的边落在格子中间时（实测是/否框 x=302），抽出的候选左边会推到格子边界
	// 304，资料框动画期分批写入还会丢掉顶部两行（302,286 -> 304,288 144x54）。
	// YESNO 检测器每帧用粉色块+锚点把真框定位到像素级，候选与检测矩形位置、
	// 尺寸都够近时，就用检测矩形校正候选，登记的是真实的 144x56。
	if (yesno_x >= 0 && yesno_y >= 0 && yesno_arts[0].width > 0 &&
	    yesno_arts[0].height > 0) {
		const int aw = yesno_arts[0].width;
		const int ah = yesno_arts[0].height;
		if (std::abs(x - yesno_x) <= 8 && std::abs(y - yesno_y) <= 8 &&
		    std::abs(width - aw) <= 8 && std::abs(height - ah) <= 8) {
			sea2_trace_event("YESNOSNAP %d,%d %dx%d -> %d,%d %dx%d", x, y,
			                 width, height, yesno_x, yesno_y, aw, ah);
			x      = yesno_x;
			y      = yesno_y;
			width  = aw;
			height = ah;
		}
	}
	// 事件提问框 / 是-否框这类小面板低于通用最小面积，但确实是窗口。
	// 只有白名单里实测过的精确尺寸才豁免，见 WindowSmallPanelSizes 定义处。
	const bool small_panel = std::any_of(
	        std::begin(WindowSmallPanelSizes),
	        std::end(WindowSmallPanelSizes),
	        [width, height](const std::pair<int, int>& size) {
	        return width == size.first && height == size.second;
	        });
	// 建筑内菜单框（码头主菜单约 75x97、事务所菜单等）常小于通用最小面积；
	// 是否放宽由当前场景 profile 决定，识别流程不再自己判断 scene_in_building。
	const bool small_area_panel =
	        wp.allow_small_area && width >= wp.min_width &&
	        height >= wp.min_height;
	if (!small_panel && !small_area_panel &&
	    (width < wp.min_width || height < wp.min_height ||
	     width * height < wp.min_area)) {
		// 候选可能还会在后续写入里继续长大，先给它重试机会。
		return WindowAccept::Retry;
	}
	// 新游戏角色资料框（ProfileDialog*）有自己的合成通路：它用横向带状擦除
	// 开合，写追踪 / 样式扫描会把这个动画的每个中间态都当成一扇新窗口。登记
	// 之后 window_restore_pixels 会把整片区域退回 4 倍原始像素，于是展开过程、
	// 展开结束后、关闭后都残留错误窗口。这块区域只由专用通路负责，通用窗口
	// 识别直接放弃。关闭时纸面会先掉到阈值以下，所以用 paint_frame 再兜一段。
	const bool profile_active =
	        portrait_scene_active || profile_dialog_paper_on_screen ||
	        (profile_dialog_paint_frame != 0 &&
	         composite_count - profile_dialog_paint_frame <= 24);
	// 小面板豁免：事件提问框悬浮在资料框纸面上方，中心必然落在资料框外
	// 矩形内，但它不属于资料框的开合动画；动画中间态尺寸不在 small_panel
	// 白名单里（实测高 73+，顶带高 41），拿不到豁免。
	if (profile_active && !small_panel &&
	    inside_profile_outer_rect(x + width / 2, y + height / 2)) {
		sea2_trace_event("REJECT profile %d,%d %dx%d", x, y, width, height);
		return WindowAccept::Reject;
	}
	// 角色选择界面的头像装饰框（含右/下阴影）不是窗口，而是底图的一部分。
	// 悬停 / 点击头像时游戏会重画这一圈，写追踪会把它当窗口；一旦登记，
	// 窗口恢复就会把高清底图的边框改回 4 倍原始像素，头像外围出现低清圈。
	if (rect_is_portrait_frame(x, y, width, height)) {
		return WindowAccept::Reject;
	}
	// 建筑内从主画面左缘开始的整幅横向重绘不是对话框。写追踪在内景
	// 逐带上色时会登记出 504x89、472x52、384x320 等长条；它们会伸进
	// 右侧面板，使旅馆主界面跟着退回原图。阈值由场景 profile 给出。
	if (wp.reject_left_wide_x_max > 0 && x <= wp.reject_left_wide_x_max &&
	    width >= wp.reject_left_wide_min_width) {
		return WindowAccept::Reject;
	}
	// 判定"整屏框体重绘"必须真的贴满内容区：左右只留几像素，上下允许
	// ContentYOffset(40) 的框体边距。旧规则"宽高同时≥60%"会把累积图糊在
	// 一起的对话框+面板（例如 416x289）误当成框体，顺手清空窗口。
	const bool whole_frame = x <= 8 && y <= ContentYOffset + 8 &&
	                         x + width >= source_width - 8 &&
	                         y + height >= source_height - ContentYOffset;
	if (whole_frame) {
		// 这一批写入就是整屏框体重绘（港口 / 航海 / 建筑进入时都会这样刷
		// 一遍）。它不是窗口，而是新的画面基准：框体照常无条件换高清，只
		// 把比它更早登记、已经被这次重绘覆盖掉的窗口作废。
		frame_base_batch = std::max(frame_base_batch, candidate.batch);
		frame_base_known = true;
		size_t kept = 0;
		for (size_t i = 0; i < window_rect_count; ++i) {
			// 同一批写入（批次号相等）里的窗口是在框体之后画的，必须保留。
			if (window_rects[i].batch >= frame_base_batch) {
				window_rects[kept++] = window_rects[i];
			}
		}
		if (kept != window_rect_count) {
		}
		window_rect_count = kept;
		return WindowAccept::Reject;
	}
	// 通用几何约束（与场景无关）：窗口是内容区内部的闭合矩形，不会贴着
	// 屏幕四边，也不会横贯整个内容区。新游戏 / 主菜单的大片天空、海面、
	// 整幅色带都贴边或横贯整屏，靠这一条先挡掉。
	if (x <= 2 || y <= 2 || x + width >= source_width - 2 ||
	    y + height >= source_height - 2) {
		return WindowAccept::Reject;
	}
	if (width * height * 100 > source_width * source_height * 60) {
		return WindowAccept::Reject;
	}
	if (width >= source_width * 3 / 4 && height * 4 < width) {
		return WindowAccept::Reject;
	}

	int paper_percent = 0;
	const auto paper = window_paper_color(source, source_width, source_height,
	                                      x, y, width, height, paper_percent);
	// 黑色既是合法颜色、又是"无纸色"哨兵（window.paper == 0 会让逐帧活性
	// 核验整个跳过纸色分支）。主色为黑时不能再声称有纸色证据，占比一律清零；
	// 真实面板的填充色不是黑色。是/否框关闭后留下的黑色淡出残影曾以此双重
	// 退化把海面登记成窗口。
	if (paper == 0) {
		paper_percent = 0;
	}
	int ring_percent   = 0;
	int weakest_side   = 0;
	window_ring_stats(source, source_width, source_height, x, y, width, height,
	                  paper, ring_percent, weakest_side);


	// 四边都必须有边框证据。旧的 `|| ring >= WindowRingStrongPercent`
	// 让最弱边可以是 0：新游戏的天空 / 海面只有一条地平线，整体占比也能
	// 过线，于是整块被当成窗口。窗口是闭合矩形，四条边都得有边框。
	// ring 统计的是"与纸色不同"的像素；没有纸色（黑色）时任何彩色像素都算
	// 边框，证据完全退化。无纸色即无ring证据。
	const bool strong_ring =
	        paper != 0 && ring_percent >= wp.ring_min_percent &&
	        weakest_side >= wp.ring_side_min_percent &&
	        paper_percent >= wp.ring_only_paper_min_percent;
	// 纸色占比高只说明这是一块均匀色，不能单独当窗口：纯天空、海面、
	// 大块面板的纸色占比都很高。至少要有边框痕迹才放行。
	const bool solid_paper =
	        paper_percent >= wp.paper_min_percent &&
	        ring_percent >= wp.solid_paper_ring_min_percent;
	// 无边框的小面板：ring 证据过不了线，纸色占绝对多数时放行。
	const bool small_panel_paper =
	        small_panel && paper_percent >= wp.small_panel_paper_min_percent;
	// 宽扁长条和窄高竖条都不是窗口：地平线、装饰边框、卷轴纹常被边框证据
	// 误认成窗口的四条边。正常窗口最宽的是资料框 242x144、最窄的是 104x128，
	// 两个方向的宽高比都远小于 5。
	if (height > 0 && width > 0 &&
	    (width > height * WindowMaxAspectRatio ||
	     height > width * WindowMaxAspectRatio)) {
		sea2_trace_event("REJECT aspect %d,%d %dx%d", x, y, width, height);
		return WindowAccept::Reject;
	}
	// 放宽面积门的场景（建筑内），小矩形要拿更硬的纸色 + 四边边框证据，
	// 避免把贴图里的小块纸色误登记成窗口（误登记会留下低清矩形）。
	const bool small_area_ok =
	        !small_area_panel ||
	        (paper_percent >= wp.small_area_paper_min_percent &&
	         ring_percent >= wp.small_area_ring_min_percent &&
	         weakest_side >= wp.small_area_side_min_percent);
	if ((!solid_paper && !strong_ring && !small_panel_paper) ||
	    !small_area_ok) {
		// 临时取证（查"浮动面板弃权不生效"后删除）：纸色 / 边框证据差在哪。
		sea2_trace_event("WINRETRY %d,%d %dx%d paper=%d/%d ring=%d/%d weak=%d/%d small=%d",
				 x, y, width, height, paper_percent, wp.paper_min_percent,
				 ring_percent, wp.ring_min_percent, weakest_side,
				 wp.ring_side_min_percent, small_panel ? 1 : 0);
		// 纸色 / 边框还没到位：淡入、逐带上色时很常见，换下一帧重试。
		return WindowAccept::Retry;
	}
	// 建筑内窗口必须四边都有完整雕刻边框（只看形状结构，不看颜色）；
	// 面板碎片 / 被菜单压出的局部纸面会缺边，不是闭合窗口。
	if (!small_panel && wp.border_ring_side_min_percent > 0 &&
	    !window_border_shape_ok(source, source_width, source_height, x, y,
	                            width, height, wp.border_ring_band,
	                            wp.border_ring_side_min_percent)) {
		sea2_trace_event("REJECT border %d,%d %dx%d", x, y, width, height);
		return WindowAccept::Reject;
	}
	// 与底图参考逐像素相同的占比过高：这是底图面板自己重画（例如港口右侧
	// 信息面板被整块当成窗口），不是压在上层的对话框 / 菜单。淡入期间
	// source 与参考不一致不会命中，等画面稳定后才做此判定。
	if (!small_panel && wp.base_same_reject_percent > 0 &&
	    frame_reference_valid.data() != nullptr) {
		int same = 0;
		int valid = 0;
		for (int sy = y; sy < y + height; ++sy) {
			const auto* src_row =
			        source + static_cast<size_t>(sy) * source_width;
			const auto* ref_row =
			        &frame_reference_low[static_cast<size_t>(sy) * VgaWidth];
			const auto* valid_row =
			        &frame_reference_valid[static_cast<size_t>(sy) * VgaWidth];
			for (int sx = x; sx < x + width; ++sx) {
				if (valid_row[sx] == 0) {
					continue;
				}
				++valid;
				if ((src_row[sx] & 0x00ffffffu) ==
				    (ref_row[sx] & 0x00ffffffu)) {
					++same;
				}
			}
		}
		if (valid > 0 &&
		    same * 100 >= valid * wp.base_same_reject_percent) {
			sea2_trace_event("REJECT base %d,%d %dx%d same=%d/%d", x, y,
			                 width, height, same, valid);
			return WindowAccept::Reject;
		}
	}
	// 临时取证（评估"用内容判据替代尺寸判据"后删除）：放行的候选靠的是哪条
	// 判据。真窗口应有边框证据（ring / weak 过线），纸面内容带条只有纸色。
	sea2_trace_event("WINPASS %d,%d %dx%d paper=%d ring=%d weak=%d by=%s%s%s%s",
			 x, y, width, height, paper_percent, ring_percent, weakest_side,
			 solid_paper ? "paper" : "", strong_ring ? "+ring" : "",
			 small_panel_paper ? "+smallpaper" : "",
			 small_area_panel ? "+smallarea" : "");
	// 形状匹配（与场景无关，不看颜色）：海水的波光明暗、淡入淡出会整体
	// 改变颜色，逐像素比色会把底图自身的新一帧误当成新窗口。窗口真正的
	// 特征是"带来了新的结构"——文字、边框、图标；底图自身的海水、岛屿、
	// 装饰框在颜色变化下仍保持相同的相邻像素关系。关系位一致即底图。
	if (window_shape_matches_reference(candidate, source, source_width,
	                                   source_height)) {
		sea2_trace_event("REJECT shape %d,%d %dx%d", x, y, width, height);
		return WindowAccept::Reject;
	}
	window_register(x, y, width, height, paper, candidate.order,
	                candidate.batch, source, source_width, source_height);
	return WindowAccept::Registered;
}

// 数字是不是被"盖住"了。数字和同一扇窗口里的文字一样，是这扇窗口的**内容**，
// 不是被窗口遮挡的东西：凡是完整包住这一格的窗口都是它的承载面板（列表面板、
// 对话框里嵌的数字栏……），承载面板被重画、刷新了 order，也不能反过来遮住
// 自己里面的数字。只有跨在格子边界上、比这一格画得更晚的窗口（压上来的
// 对话框、菜单）才算盖住。这和文字走的"部分遮挡只认登记遮挡矩形"是同一层。
bool ascii_window_occluded(const int x_fb, const int y_fb, const int cell_x,
                           const int cell_y, const uint32_t cell_order)
{
	const int cy = cell_y + ContentYOffset;
	for (size_t i = 0; i < window_rect_count; ++i) {
		const auto& window = window_rects[i];
		if (window.order <= cell_order) {
			continue;
		}
		if (x_fb < window.x || x_fb >= window.x + window.width ||
		    y_fb < window.y || y_fb >= window.y + window.height) {
			continue;
		}
		const bool carries =
		        window.x <= cell_x && window.y <= cy &&
		        window.x + window.width >= cell_x + AsciiGlyphWidth &&
		        window.y + window.height >= cy + AsciiGlyphHeight;
		if (carries) {
			// 承载这一格的窗口：是它的层，不是压在上面的东西。
			continue;
		}
		return true;
	}
	return false;
}

bool window_covered_by_newer(const int x, const int y, const uint32_t order,
                             const uint32_t batch)
{
	for (size_t i = 0; i < window_rect_count; ++i) {
		const auto& other = window_rects[i];
		// 先比批次号：批次更大的一定是后画的，即使两批之间没有 blit、
		// blit_order 完全相同。批次相同再比 order。
		// 调用方传 IgnoreWriteBatch 表示"自己只有次序没有批次号，不比批次"：
		// 那时只比 order。0xffffffff 比所有批次号都大、又和谁都不相等，
		// 不特判的话下面这条永远判不出"更新"，窗口弃权就是死代码。
		const bool newer =
		    batch == IgnoreWriteBatch
		        ? other.order > order
		        : (other.batch > batch ||
		           (other.batch == batch && other.order > order));
		if (!newer) {
			continue;
		}
		if (x >= other.x - WindowOcclusionMargin &&
		    x < other.x + other.width + WindowOcclusionMargin &&
		    y >= other.y - WindowOcclusionMargin &&
		    y < other.y + other.height + WindowOcclusionMargin) {
			return true;
		}
	}
	return false;
}

bool sea2_hd_window_covers(const int x, const int y, const uint32_t order)
{
	return window_covered_by_newer(x, y, order, IgnoreWriteBatch);
}

// 每帧核对窗口。只在"露出来的边框"上取样：被更新的窗口或指针盖住的采样
// 点跳过，不算不符。露出的采样点太少时保留记录（部分遮挡），等它再露出来；
// 只有露出的边框也持续不符，才判定窗口真的消失。
// 对话框纸面颜色：米黄 (r243,g227,b210) 及其内侧浅色 (243,210,162)。
// 取自造船厂界面的实测调色板值。
static bool style_paper_like(const uint32_t c)
{
	const int r = static_cast<int>((c >> 16) & 0xff);
	const int g = static_cast<int>((c >> 8) & 0xff);
	const int b = static_cast<int>(c & 0xff);
	const bool main = std::abs(r - 243) <= 24 && std::abs(g - 227) <= 24 &&
	                  std::abs(b - 210) <= 24;
	const bool inner = std::abs(r - 243) <= 16 && std::abs(g - 210) <= 16 &&
	                   std::abs(b - 162) <= 16;
	return main || inner;
}

// 对话框边框棕色：深棕 (130,97,49) 与浅棕 (146,130,97)。
static bool style_frame_like(const uint32_t c)
{
	const int r = static_cast<int>((c >> 16) & 0xff);
	const int g = static_cast<int>((c >> 8) & 0xff);
	const int b = static_cast<int>(c & 0xff);
	const bool dark = std::abs(r - 130) <= 28 && std::abs(g - 97) <= 28 &&
	                  std::abs(b - 49) <= 32;
	const bool light = std::abs(r - 146) <= 24 && std::abs(g - 130) <= 24 &&
	                   std::abs(b - 97) <= 24;
	return dark || light;
}

// 对话框边框颜色不只有船厂那套棕色：码头菜单等用黑/橙雕刻边框
// （实测 (210,65,0)、(243,162,97)、(0,0,0)）。文字墨色是纯黑/深蓝，
// 不带暖色饱和，所以用暖色饱和度区分"边框"与"文字间隙"。
static bool style_dialog_border_like(const uint32_t c)
{
	if (style_frame_like(c)) {
		return true;
	}
	const int r = static_cast<int>((c >> 16) & 0xff);
	const int g = static_cast<int>((c >> 8) & 0xff);
	const int b = static_cast<int>(c & 0xff);
	const int mx = std::max(r, std::max(g, b));
	const int mn = std::min(r, std::min(g, b));
	return mx - mn >= 50 && r >= g && g >= b && r >= 120;
}

// 形状化边框窗口检测：直接找四条边闭合的雕刻边框矩形，完全不依赖内部纸面
// 颜色/是否被菜单高亮条切成几段。先把"±2 邻域内有颜色变化"的像素标成结构
// 像素（只有相等关系，忽略具体 RGB），横向连续结构带作为上下边框候选，再
// 配对并检查左右竖边连续覆盖，得到完整外框矩形。
void detect_shape_frame_dialogs(const uint32_t* source,
                                const int source_width,
                                const int source_height)
{
	const auto& wp = window_profile_active();
	if (wp.border_ring_side_min_percent <= 0 || !source ||
	    source_width <= 0 || source_height <= 0) {
		return;
	}
	const int total = source_width * source_height;
	static std::vector<uint8_t> str;
	str.assign(static_cast<size_t>(total), 0);
	for (int y = 0; y < source_height; ++y) {
		for (int x = 0; x < source_width; ++x) {
			if (source_shape_structured(source, source_width, source_height,
			                            x, y)) {
				str[static_cast<size_t>(y) * source_width + x] = 1;
			}
		}
	}
	struct Run {
		int x0;
		int x1;
	};
	struct HBand {
		int x0;
		int x1;
		int y0;
		int y1;
	};
	std::vector<HBand> bands;
	bands.reserve(64);
	std::vector<HBand> active;
	active.reserve(16);
	std::array<Run, 32> runs = {};
	constexpr int MinRunLen = 32;
	for (int y = 0; y < source_height; ++y) {
		const uint8_t* row = str.data() + static_cast<size_t>(y) * source_width;
		size_t run_count   = 0;
		for (int x = 0; x < source_width;) {
			if (!row[x]) {
				++x;
				continue;
			}
			const int start = x;
			int last        = x;
			while (x + 1 < source_width) {
				if (row[x + 1]) {
					++x;
					last = x;
				} else if (x + 2 < source_width && row[x + 2]) {
					x += 2;
					last = x;
				} else {
					break;
				}
			}
			if (last - start + 1 >= MinRunLen && run_count < runs.size()) {
				runs[run_count++] = {start, last};
			}
			++x;
		}
		std::array<bool, 32> run_used = {};
		std::vector<HBand> next;
		next.reserve(16);
		for (const auto& band : active) {
			if (band.y1 != y - 1) {
				bands.push_back(band);
				continue;
			}
			bool extended = false;
			for (size_t j = 0; j < run_count; ++j) {
				if (run_used[j]) {
					continue;
				}
				const int overlap =
				        std::min(band.x1, runs[j].x1) -
				        std::max(band.x0, runs[j].x0) + 1;
				const int rw = runs[j].x1 - runs[j].x0 + 1;
				const int bw = band.x1 - band.x0 + 1;
				if (overlap * 100 >= rw * 70 &&
				    overlap * 100 >= bw * 70) {
					run_used[j] = true;
					HBand b = band;
					b.x0 = std::min(b.x0, runs[j].x0);
					b.x1 = std::max(b.x1, runs[j].x1);
					b.y1 = y;
					next.push_back(b);
					extended = true;
					break;
				}
			}
			if (!extended) {
				bands.push_back(band);
			}
		}
		for (size_t j = 0; j < run_count; ++j) {
			if (!run_used[j]) {
				next.push_back({runs[j].x0, runs[j].x1, y, y});
			}
		}
		active.swap(next);
	}
	for (const auto& band : active) {
		bands.push_back(band);
	}
	const auto side_coverage = [&](const int y0, const int y1, const int xa,
	                               const int xb) -> int {
		const int rows = y1 - y0 + 1;
		if (rows <= 0 || xb < xa) {
			return 0;
		}
		int covered = 0;
		for (int y = y0; y <= y1; ++y) {
			const uint8_t* row =
			        str.data() + static_cast<size_t>(y) * source_width;
			bool any = false;
			for (int x = std::max(0, xa);
			     x <= std::min(source_width - 1, xb); ++x) {
				if (row[x]) {
					any = true;
					break;
				}
			}
			if (any) {
				++covered;
			}
		}
		return covered * 100 / rows;
	};
	const int side_min = wp.border_ring_side_min_percent;
	for (size_t ai = 0; ai < bands.size(); ++ai) {
		const auto& top = bands[ai];
		const int th  = top.y1 - top.y0 + 1;
		if (th < 2 || th > 16) {
			continue;
		}
		for (size_t bi = 0; bi < bands.size(); ++bi) {
			const auto& bottom = bands[bi];
			if (bottom.y0 <= top.y1) {
				continue;
			}
			const int bh = bottom.y1 - bottom.y0 + 1;
			if (bh < 2 || bh > 16) {
				continue;
			}
			const int x0 = std::min(top.x0, bottom.x0);
			const int x1 = std::max(top.x1, bottom.x1);
			const int w  = x1 - x0 + 1;
			const int h  = bottom.y1 - top.y0 + 1;
			if (w < wp.min_width || h < wp.min_height || w > 360 ||
			    h > 320) {
				continue;
			}
			if (std::abs(top.x0 - bottom.x0) > 6 ||
			    std::abs(top.x1 - bottom.x1) > 6) {
				continue;
			}
			const int left_cov = side_coverage(top.y1, bottom.y0, x0,
			                                   x0 + std::min(7, w / 3));
			const int right_cov = side_coverage(
			        top.y1, bottom.y0, x1 - std::min(7, w / 3), x1);
			if (left_cov < side_min || right_cov < side_min) {
				continue;
			}
			sea2_trace_event("SHAPEFRAME %d,%d %dx%d", x0, top.y0, w, h);
			window_merge_candidate(x0, top.y0, x1, bottom.y1);
		}
	}
}

// 手工高亮条等窗口内部内容会把纸面切成上下两段，样式/纸面扫描只拿到下半段。
// 若当前矩形左右两侧仍是连续的雕刻边框竖边，说明窗口在内部被截断，应沿竖边
// 向上/向下扩展到边框外缘，恢复完整窗口矩形。
static void expand_candidate_along_border_sides(const uint32_t* source,
                                                const int source_width,
                                                const int source_height,
                                                int& x0, int& y0, int& x1,
                                                int& y1,
                                                const uint32_t paper_color)
{
	const int in_x0 = x0;
	const int in_y0 = y0;
	const int in_x1 = x1;
	const int in_y1 = y1;
	const int in_w  = in_x1 - in_x0 + 1;
	const int in_h  = in_y1 - in_y0 + 1;
	// 只对窄窗口（建筑菜单）做边框还原；港口右侧面板宽度 135+ 不在范围内。
	if (in_w < 48 || in_h < 24 || in_w > 108) {
		return;
	}
	// 行/列统计：一条线是否像雕刻边框的实心细条——主色占整条 ≥65%、相邻
	// 同色比例 ≥50%、且主色不是纸色。面板底纹、正文行、抖动行都达不到。
	struct LineStats {
		bool band    = false;
		uint32_t dom = 0;
	};
	const auto line_stats_impl = [&](const uint32_t* line, const int step,
	                                 const int count) -> LineStats {
		uint32_t colors[16] = {};
		int counts[16]      = {};
		int n               = 0;
		int solid           = 0;
		uint32_t prev       = 0;
		for (int i = 0; i < count; ++i) {
			const uint32_t c = line[static_cast<size_t>(i) * step] & 0x00ffffffu;
			if (i > 0 && c == prev) {
				++solid;
			}
			prev = c;
			int k = 0;
			for (; k < n; ++k) {
				if (colors[k] == c) {
					++counts[k];
					break;
				}
			}
			if (k == n && n < 16) {
				colors[n] = c;
				counts[n] = 1;
				++n;
			}
		}
		int best     = 0;
		uint32_t dom = 0;
		for (int k = 0; k < n; ++k) {
			if (counts[k] > best) {
				best = counts[k];
				dom  = colors[k];
			}
		}
		LineStats st;
		st.dom  = dom;
		st.band = count >= 2 && best * 100 >= count * 65 &&
		          solid * 100 >= (count - 1) * 50 && dom != paper_color;
		return st;
	};
	const auto row_stats = [&](const int y, const int ax0, const int ax1) {
		const int count = ax1 - ax0 + 1;
		const uint32_t* line =
		        source + static_cast<size_t>(y) * source_width + ax0;
		return line_stats_impl(line, 1, count);
	};
	const auto col_stats = [&](const int x, const int ay0, const int ay1) {
		const int count = ay1 - ay0 + 1;
		const uint32_t* line =
		        source + static_cast<size_t>(ay0) * source_width + x;
		return line_stats_impl(line, source_width, count);
	};
	// 不再依赖左右竖边判据做上下扩展：边框外垫着港口面板纹理时该判据会
	// 一路越界（实测扩到 141..245），选中高亮条/光标动画也会把它打断，
	// 导致窗口被截短。改为直接在候选上下方一定范围里找"横向边框带"：
	// 连续 2..14 行实心条纹，且带内主色至少变化一次（真边框由多种颜色
	// 条纹组成；选中高亮条是十几行同色黑底，长度和颜色都不满足）。
	struct Band {
		int a = 0;
		int b = 0;
	};
	const auto frame_line_bands = [&](const int lo_in, const int hi_in,
	                                  const int fixed_a, const int fixed_b,
	                                  const bool by_row) {
		std::vector<Band> bands;
		const int limit = by_row ? source_height : source_width;
		const int lo    = std::max(0, lo_in);
		const int hi    = std::min(limit - 1, hi_in);
		int start       = -1;
		uint32_t first_dom = 0;
		bool multi         = false;
		const auto flush   = [&](const int end) {
			if (start >= 0) {
				const int len = end - start + 1;
				if (len >= 2 && len <= 14 && multi) {
					bands.push_back(Band{start, end});
				}
			}
			start = -1;
		};
		for (int i = lo; i <= hi; ++i) {
			const LineStats st =
			        by_row ? row_stats(i, fixed_a, fixed_b)
			               : col_stats(i, fixed_a, fixed_b);
			if (st.band) {
				if (start < 0) {
					start     = i;
					first_dom = st.dom;
					multi     = false;
				} else if (st.dom != first_dom) {
					multi = true;
				}
			} else {
				flush(i - 1);
			}
		}
		flush(hi);
		return bands;
	};
	int new_y0 = in_y0;
	int new_y1 = in_y1;
	{
		const auto top_bands = frame_line_bands(
		        in_y0 - 44, in_y0 + 10, in_x0, in_x1, true);
		if (!top_bands.empty()) {
			new_y0 = top_bands.front().a;
		}
		const auto bot_bands = frame_line_bands(
		        in_y1 - 14, in_y1 + 24, in_x0, in_x1, true);
		if (!bot_bands.empty()) {
			new_y1 = bot_bands.back().b;
		}
	}
	if (new_y0 >= new_y1 || new_y1 - new_y0 + 1 < 24) {
		new_y0 = in_y0;
		new_y1 = in_y1;
	}
	int new_x0 = in_x0;
	int new_x1 = in_x1;
	{
		const auto col_bands = frame_line_bands(
		        in_x0 - 28, in_x1 + 12, new_y0, new_y1, false);
		if (!col_bands.empty()) {
			new_x0 = col_bands.front().a;
			new_x1 = col_bands.back().b;
		}
	}
	if (new_x0 >= new_x1 || new_x1 - new_x0 + 1 < 48) {
		new_x0 = in_x0;
		new_x1 = in_x1;
	}
	x0 = new_x0;
	y0 = new_y0;
	x1 = new_x1;
	y1 = new_y1;
	// 同一组几何每帧重复，只在变化时记录，避免日志刷屏拖慢帧率。
	static int last_expand[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
	const int cur_expand[8]   = {
	        in_x0, in_y0, in_x1 - in_x0 + 1, in_y1 - in_y0 + 1,
	        x0, y0, x1 - x0 + 1, y1 - y0 + 1};
	bool changed = false;
	for (int k = 0; k < 8; ++k) {
		if (last_expand[k] != cur_expand[k]) {
			changed = true;
			last_expand[k] = cur_expand[k];
		}
	}
	if (changed) {
		sea2_trace_event(
		        "EXPAND in=%d,%d %dx%d out=%d,%d %dx%d", in_x0, in_y0,
		        in_x1 - in_x0 + 1, in_y1 - in_y0 + 1, x0, y0, x1 - x0 + 1,
		        y1 - y0 + 1);
	}
}

// 形状化窗口检测（不看绝对颜色）：画面中窗口纸面是一块平坦单色连通域，
// 外圈被雕刻边框完整包住；边框把窗口内纸面与外面同色的面板纸面彻底隔开。
// 用"像素是否等于右下邻居"求平坦域，再按几何环带是否被结构像素包住来判定，
// 淡入淡出/调色板轮换只会全局改颜色，不改变这些相等关系。
void detect_flat_framed_dialogs(const uint32_t* source, const int source_width,
                                const int source_height)
{
	const auto& wp = window_profile_active();
	const int margin = wp.style_narrow_block_border_margin;
	if (margin <= 0 || !source || source_width <= 0 || source_height <= 0) {
		return;
	}
	const int total = source_width * source_height;
	static std::vector<uint8_t> flat;
	static std::vector<uint8_t> visited;
	static std::vector<int> queue;
	flat.assign(static_cast<size_t>(total), 0);
	visited.assign(static_cast<size_t>(total), 0);
	queue.resize(static_cast<size_t>(total));

	const auto color_at = [&](const int x, const int y) -> uint32_t {
		return source[static_cast<size_t>(y) * source_width + x] & 0x00ffffffu;
	};
	// 平坦像素：与右、下、右下邻居颜色完全相等（只看相等关系，不看 RGB 值）。
	for (int y = 0; y + 1 < source_height; ++y) {
		const auto* line = source + static_cast<size_t>(y) * source_width;
		const auto* down = line + source_width;
		for (int x = 0; x + 1 < source_width; ++x) {
			const uint32_t c = line[x] & 0x00ffffffu;
			if (c == (line[x + 1] & 0x00ffffffu) &&
			    c == (down[x] & 0x00ffffffu) &&
			    c == (down[x + 1] & 0x00ffffffu)) {
				flat[static_cast<size_t>(y) * source_width + x] = 1;
			}
		}
	}

	// 结构像素：半径 2 内出现不同颜色（雕刻纹呈 2px 左右交替，纸面/纯色块没有）。
	const auto structured_at = [&](const int x, const int y) -> bool {
		return source_shape_structured(source, source_width, source_height, x,
		                               y);
	};

	for (int start_idx = 0; start_idx < total; ++start_idx) {
		if (!flat[static_cast<size_t>(start_idx)] ||
		    visited[static_cast<size_t>(start_idx)]) {
			continue;
		}
		int head = 0;
		int tail = 0;
		queue[static_cast<size_t>(tail++)] = start_idx;
		visited[static_cast<size_t>(start_idx)] = 1;
		int min_x = source_width;
		int max_x = -1;
		int min_y = source_height;
		int max_y = -1;
		int area = 0;
		while (head < tail) {
			const int pos = queue[static_cast<size_t>(head++)];
			const int px = pos % source_width;
			const int py = pos / source_width;
			++area;
			min_x = std::min(min_x, px);
			max_x = std::max(max_x, px);
			min_y = std::min(min_y, py);
			max_y = std::max(max_y, py);
			const int nbr[4] = {
			        px + 1 < source_width ? pos + 1 : -1,
			        px > 0 ? pos - 1 : -1,
			        py + 1 < source_height ? pos + source_width : -1,
			        py > 0 ? pos - source_width : -1,
			};
			for (int k = 0; k < 4; ++k) {
				const int np = nbr[k];
				if (np < 0 || !flat[static_cast<size_t>(np)] ||
				    visited[static_cast<size_t>(np)]) {
					continue;
				}
				visited[static_cast<size_t>(np)] = 1;
				queue[static_cast<size_t>(tail++)] = np;
			}
		}
		const int inner_w = max_x - min_x + 1;
		const int inner_h = max_y - min_y + 1;
		if (inner_w < 32 || inner_h < 24) {
			continue;
		}
		const int fill = area * 100 / (inner_w * inner_h);
		if (fill < wp.flat_min_fill_percent) {
			continue;
		}
		// 内纸面外扩一圈到雕刻边框外缘；+1 抵消平坦像素在右/下边少算的一列。
		const int expand = margin + 1;
		const int ox0 = std::max(0, min_x - expand);
		const int oy0 = std::max(0, min_y - expand);
		const int ox1 = std::min(source_width - 1, max_x + expand);
		const int oy1 = std::min(source_height - 1, max_y + expand);
		const int outer_w = ox1 - ox0 + 1;
		const int outer_h = oy1 - oy0 + 1;
		if (outer_w < wp.min_width || outer_h < wp.min_height ||
		    outer_w > 360 || outer_h > 320) {
			continue;
		}
		// 窄菜单由样式扫描 + 竖边扩展处理；这里只负责较宽的独立边框窗口，
		// 避免把被选中高亮条截断的菜单下半段当作独立窗口登记。
		if (outer_w < 100) {
			continue;
		}
		// 环带形状核验：内纸面四周外圈必须被连续的雕刻纹（结构像素）包住。
		int side_total[4] = {};
		int side_struct[4] = {};
		int ring_total = 0;
		int ring_struct = 0;
		for (int y = oy0; y <= oy1; ++y) {
			for (int x = ox0; x <= ox1; ++x) {
				if (x >= min_x && x <= max_x && y >= min_y &&
				    y <= max_y) {
					continue;
				}
				const bool st = structured_at(x, y);
				++ring_total;
				if (st) {
					++ring_struct;
				}
				int side = 2;
				if (y < min_y) {
					side = 0;
				} else if (y > max_y) {
					side = 1;
				} else if (x < min_x) {
					side = 2;
				} else {
					side = 3;
				}
				++side_total[side];
				if (st) {
					++side_struct[side];
				}
			}
		}
		const int ring_pct =
		        ring_total ? ring_struct * 100 / ring_total : 0;
		int sides_ok = 0;
		for (int k = 0; k < 4; ++k) {
			if (side_total[k] > 0 &&
			    side_struct[k] * 100 >= side_total[k] * 35) {
				++sides_ok;
			}
		}
		if (ring_pct < 50 || sides_ok < 3) {
			continue;
		}
		if (wp.border_ring_side_min_percent > 0 &&
		    !window_border_shape_ok(source, source_width, source_height, ox0,
		                            oy0, outer_w, outer_h,
		                            wp.border_ring_band,
		                            wp.border_ring_side_min_percent)) {
			static int last_rej_flat[4] = {-1, -1, -1, -1};
			if (last_rej_flat[0] != ox0 || last_rej_flat[1] != oy0 ||
			    last_rej_flat[2] != outer_w || last_rej_flat[3] != outer_h) {
				last_rej_flat[0] = ox0;
				last_rej_flat[1] = oy0;
				last_rej_flat[2] = outer_w;
				last_rej_flat[3] = outer_h;
				sea2_trace_event("REJECT border %d,%d %dx%d by=flat", ox0,
				                 oy0, outer_w, outer_h);
			}
			continue;
		}
		sea2_trace_event(
		        "FLATBLK inner=%d,%d %dx%d outer=%d,%d %dx%d fill=%d ring=%d sides=%d",
		        min_x, min_y, inner_w, inner_h, ox0, oy0, outer_w, outer_h,
		        fill, ring_pct, sides_ok);
		window_merge_candidate(ox0, oy0, ox1, oy1);
	}
}

// 纯画面样式匹配：找大块米黄纸面，外圈验棕框，四条边至少三条成立就登记。
// 不依赖写追踪，建筑内动画也不会影响它。
void detect_dialogs_by_style(const uint32_t* source, const int source_width,
                             const int source_height)
{
	if (!source) {
		return;
	}
	const auto& wp = window_profile_active();
	if (wp.style_narrow_block_border_margin > 0) {
		detect_flat_framed_dialogs(source, source_width, source_height);
	}
	// ---- 结构化颜色判据 ----
	// 先按 8×8 块求主色与占比。纸面不再限定为某一组米黄 RGB：任何
	// 块内足够均匀、亮度又不低的颜色都可以是纸面；边框也不再限定为
	// 棕色，只要四周边带里存在明显比纸面更暗的像素即可（真正的对话框
	// 一定被更暗的框线围住，而两块相邻的亮色面板之间没有暗色分隔）。
	const auto luma = [](const uint32_t c) {
		const int r = static_cast<int>((c >> 16) & 0xff);
		const int g = static_cast<int>((c >> 8) & 0xff);
		const int b = static_cast<int>(c & 0xff);
		return (r * 299 + g * 587 + b * 114) / 1000;
	};
	for (int by = 0; by < FrameDiffRows; ++by) {
		for (int bx = 0; bx < FrameDiffCols; ++bx) {
			std::array<uint32_t, 8> colors = {};
			std::array<int, 8> counts      = {};
			int used                       = 0;
			int total                      = 0;
			for (int sy = 0; sy < FrameDiffBlock; sy += 2) {
				const int py = by * FrameDiffBlock + sy;
				if (py >= source_height) {
					break;
				}
				const auto* line =
				        source + static_cast<size_t>(py) * source_width;
				for (int sx = 0; sx < FrameDiffBlock; sx += 2) {
					const int px = bx * FrameDiffBlock + sx;
					if (px >= source_width) {
						break;
					}
					const uint32_t c = line[px] & 0x00ffffffu;
					++total;
					int found = -1;
					for (int i = 0; i < used; ++i) {
						if (colour_close(colors[i], c)) {
							found = i;
							break;
						}
					}
					if (found >= 0) {
						++counts[found];
					} else if (used < static_cast<int>(colors.size())) {
						colors[used] = c;
						counts[used] = 1;
						++used;
					}
				}
			}
			int best = 0;
			for (int i = 1; i < used; ++i) {
				if (counts[i] > counts[best]) {
					best = i;
				}
			}
			auto& out = style_blocks[by * FrameDiffCols + bx];
			out.color = used ? colors[best] : 0;
			out.ratio = (used && total)
			                    ? static_cast<uint8_t>(counts[best] * 100 / total)
			                    : 0;
		}
	}
	const auto block_at = [&](const int x, const int y) -> const StyleBlockInfo& {
		const int bx = std::clamp(x / FrameDiffBlock, 0, FrameDiffCols - 1);
		const int by = std::clamp(y / FrameDiffBlock, 0, FrameDiffRows - 1);
		return style_blocks[by * FrameDiffCols + bx];
	};
	// 这一像素是不是纸面：已知米黄直接通过；否则要求所在块足够均匀，
	// 且块主色不是暗色（暗色是边框 / 墨色 / 阴影）。
	const auto paper_at = [&](const int x, const int y, const uint32_t c) {
		if (style_paper_like(c)) {
			return true;
		}
		// 暖色雕刻边框（橙/棕）不能因为所在 8x8 块均匀、亮度够就被当成纸面，
		// 否则边框行会产出纸面段，横向/纵向都会跨过边框把两块窗口粘起来。
		if (style_dialog_border_like(c)) {
			return false;
		}
		const auto& blk = block_at(x, y);
		return blk.ratio >= 70 && luma(blk.color) >= 120 &&
		       colour_close(blk.color, c);
	};
	struct Block {
		int x0;
		int x1;
		int y0;
		int y1;
		int missed;
		uint32_t paper;
	};
	const auto side_ratio = [&](const int x0, const int x1, const int y0,
	                            const int y1, const uint32_t paper) {
		int total = 0;
		int hits  = 0;
		for (int y = y0; y <= y1; ++y) {
			if (y < 0 || y >= source_height) {
				continue;
			}
			const auto* line = source + static_cast<size_t>(y) * source_width;
			for (int x = x0; x <= x1; ++x) {
				if (x < 0 || x >= source_width) {
					continue;
				}
				++total;
				const uint32_t c = line[x] & 0x00ffffffu;
				// 传统棕框是强证据；否则要求明显比纸面更暗，等价于
				// "这里有一条通用边框线"。
				if (style_frame_like(c) ||
				    (paper != 0 && luma(c) + 40 <= luma(paper))) {
					++hits;
				}
			}
		}
		return total == 0 ? 0 : hits * 100 / total;
	};
	const auto close_block = [&](const Block& blk) {
		const int w = blk.x1 - blk.x0 + 1;
		const int h = blk.y1 - blk.y0 + 1;
		const int r_top    = side_ratio(blk.x0, blk.x1, blk.y0 - 3, blk.y0 - 1,
		                                blk.paper);
		const int r_bottom = side_ratio(blk.x0, blk.x1, blk.y1 + 1, blk.y1 + 3,
		                                blk.paper);
		const int r_left   = side_ratio(blk.x0 - 3, blk.x0 - 1, blk.y0, blk.y1,
		                                blk.paper);
		const int r_right  = side_ratio(blk.x1 + 1, blk.x1 + 3, blk.y0, blk.y1,
		                                blk.paper);
		int ok = 0;
		if (r_top >= 20) {
			++ok;
		}
		if (r_bottom >= 20) {
			++ok;
		}
		if (r_left >= 20) {
			++ok;
		}
		if (r_right >= 20) {
			++ok;
		}
		if (wp.style_narrow_block_max_width > 0 && w >= 40 &&
		    w < wp.style_narrow_block_max_width && h >= 20) {
			sea2_trace_event("STYLEBLK %d,%d %dx%d sides=%d/%d/%d/%d ok=%d",
			                 blk.x0, blk.y0, w, h, r_top, r_bottom, r_left,
			                 r_right, ok);
		}
		// 纸面块的最小尺寸由场景 profile 给出（建筑内小菜单可更窄），
		// 仍要求至少三条边有边框。
		if (w < wp.style_min_block_width || h < wp.style_min_block_height) {
			return;
		}
		if (ok < 3) {
			return;
		}
		sea2_trace_event("STYLE %d,%d %dx%d sides=%d/%d/%d/%d", blk.x0, blk.y0,
		                 w, h, r_top, r_bottom, r_left, r_right);
		// 样式扫描不再直接登记：它只说明"这里像纸面"，必须和写追踪 / 帧差
		// 一样走候选与统一验收，否则一块静态的大色面就能绕过纸色、边框、
		// 几何全部判据直接变成窗口。
		int cx0 = blk.x0;
		int cy0 = blk.y0;
		int cx1 = blk.x1;
		int cy1 = blk.y1;
		// 窄块只覆盖内侧纸面，外圈棕色粗框（实测约 8px）要被一起恢复，
		// 否则边框一带仍会露出底图面板的高清像素。
		if (wp.style_narrow_block_border_margin > 0 &&
		    w < wp.style_narrow_block_max_width) {
			const int margin = wp.style_narrow_block_border_margin;
			cx0 = std::max(0, cx0 - margin);
			cy0 = std::max(0, cy0 - margin);
			cx1 = std::min(source_width - 1, cx1 + margin);
			cy1 = std::min(source_height - 1, cy1 + margin);
		}
		if (wp.border_ring_side_min_percent > 0) {
			if (w < wp.style_narrow_block_max_width) {
				expand_candidate_along_border_sides(
				        source, source_width, source_height, cx0, cy0, cx1,
				        cy1, blk.paper);
			}
			if (!window_border_shape_ok(source, source_width, source_height,
			                            cx0, cy0, cx1 - cx0 + 1,
			                            cy1 - cy0 + 1,
			                            wp.border_ring_band,
			                            wp.border_ring_side_min_percent)) {
				static int last_rej_style[4] = {-1, -1, -1, -1};
				const int cur_rej_style[4]   = {cx0, cy0, cx1 - cx0 + 1,
				                                cy1 - cy0 + 1};
				if (last_rej_style[0] != cur_rej_style[0] ||
				    last_rej_style[1] != cur_rej_style[1] ||
				    last_rej_style[2] != cur_rej_style[2] ||
				    last_rej_style[3] != cur_rej_style[3]) {
					for (int k = 0; k < 4; ++k) {
						last_rej_style[k] = cur_rej_style[k];
					}
					sea2_trace_event("REJECT border %d,%d %dx%d by=style",
					                 cx0, cy0, cx1 - cx0 + 1,
					                 cy1 - cy0 + 1);
				}
				return;
			}
		}
		window_merge_candidate(cx0, cy0, cx1, cy1);
	};

	std::array<Block, 16> open = {};
	size_t open_count          = 0;
	struct Seg {
		int x0;
		int x1;
		uint32_t paper;
	};
	// 对话框中间的文字是深色，会把一行纸面切成多段。允许段内夹杂这么宽的
	// 非纸色（字缝 / 笔画），把被文字打断的纸面重新接成一段。最大间隙、
	// 是否禁止跨框、最小段长与纸色占比均由当前场景 profile 决定。
	const int min_span = wp.style_min_span;
	const int min_paper_percent = wp.style_min_paper_percent;
	for (int y = 0; y < source_height; ++y) {
		const auto* line = source + static_cast<size_t>(y) * source_width;
		std::array<Seg, 8> segs = {};
		size_t seg_count        = 0;
		int run_start = -1;
		int run_end   = -1;
		int run_paper = 0;
		const auto gap_has_frame = [&](const int from, const int to) {
			for (int gx = std::max(0, from);
			     gx <= std::min(source_width - 1, to); ++gx) {
				if (style_dialog_border_like(line[gx] & 0x00ffffffu)) {
					return true;
				}
			}
			return false;
		};
		for (int x = 0; x < source_width;) {
			if (!paper_at(x, y, line[x] & 0x00ffffffu)) {
				++x;
				continue;
			}
			const int start = x;
			while (x < source_width &&
			       paper_at(x, y, line[x] & 0x00ffffffu)) {
				++x;
			}
			const int end = x - 1;
			const auto close_run = [&]() {
				if (run_start < 0) {
					return;
				}
				const int span = run_end - run_start + 1;
				// 纸色要占整段的足够比例，避免把背景上零散同色像素连成假块。
				if (span >= min_span &&
				    run_paper * 100 >= span * min_paper_percent &&
				    seg_count < segs.size()) {
					segs[seg_count++] = {run_start, run_end,
					                     line[run_start] & 0x00ffffffu};
				}
				run_start = -1;
			};
			bool connect = false;
			if (run_start >= 0) {
				const int gap = start - run_end - 1;
				const bool frame_gap = gap_has_frame(run_end + 1, start - 1);
				if (gap <= wp.style_ink_gap &&
				    !(wp.style_break_on_frame_gap && frame_gap)) {
					connect = true;
				} else if (wp.style_max_ink_gap > wp.style_ink_gap &&
				           gap <= wp.style_max_ink_gap && !frame_gap) {
					connect = true;
				}
			}
			if (connect) {
				run_paper += end - start + 1;
				run_end = end;
			} else {
				close_run();
				run_start = start;
				run_end   = end;
				run_paper = end - start + 1;
			}
		}
		if (run_start >= 0) {
			const int span = run_end - run_start + 1;
			if (span >= min_span &&
			    run_paper * 100 >= span * min_paper_percent &&
			    seg_count < segs.size()) {
				segs[seg_count++] = {run_start, run_end,
				                     line[run_start] & 0x00ffffffu};
			}
		}
		std::array<Block, 16> next = {};
		size_t next_count          = 0;
		std::array<bool, 8> used   = {};
		for (size_t i = 0; i < open_count; ++i) {
			bool extended = false;
			for (size_t j = 0; j < seg_count; ++j) {
				if (used[j]) {
					continue;
				}
				// 抖动纸面的左右端点会随行相位变化，不要求端点完全相等；
				// 但纵向两块纸面必须彼此都被覆盖大半才算同一块。只按较窄
				// 一侧算比例会让窄菜单纸面被横贯整屏的假纸面块吞并——菜单
				// 和右侧面板纸色相同、中间隔着完整棕色边框，两者不能合并。
				const int overlap = std::min(segs[j].x1, open[i].x1) -
				                    std::max(segs[j].x0, open[i].x0) + 1;
				const int seg_w = segs[j].x1 - segs[j].x0 + 1;
				const int blk_w = open[i].x1 - open[i].x0 + 1;
				if (overlap > 0 &&
				    overlap * 100 >= seg_w * wp.style_min_overlap_percent &&
				    overlap * 100 >= blk_w * wp.style_min_overlap_percent) {
					used[j]        = true;
					open[i].x0     = std::min(open[i].x0, segs[j].x0);
					open[i].x1     = std::max(open[i].x1, segs[j].x1);
					open[i].y1     = y;
					open[i].missed = 0;
					if (next_count < next.size()) {
						next[next_count++] = open[i];
					}
					extended = true;
					break;
				}
			}
			if (!extended) {
				// 纵向同样以边框为界：当前行在块宽度范围内若出现
				// 连续的非纸面长条（完整的横向边框线），说明两块纸面
				// 分属不同窗口，立即收块，不能再用 missed 容忍跨过去。
				bool horizontal_border = false;
				if (wp.style_break_on_frame_gap) {
					const int bwidth = open[i].x1 - open[i].x0 + 1;
					int run = 0;
					int longest = 0;
					for (int gx = open[i].x0; gx <= open[i].x1; ++gx) {
						if (gx < 0 || gx >= source_width ||
						    !paper_at(gx, y, line[gx] & 0x00ffffffu)) {
							++run;
							longest = std::max(longest, run);
						} else {
							run = 0;
						}
					}
					horizontal_border =
					        bwidth > 0 && longest * 100 >= bwidth * 70;
				}
				// 菜单各栏之间有一至数像素高的横向分隔框。让纸面块跨过
				// 这条细线继续配对，否则每一栏都只有十几像素高，必然被
				// 当成小块丢弃，整个菜单也就进不了窗口矩形。
				if (!horizontal_border && open[i].missed < 4 &&
				    next_count < next.size()) {
					auto carried = open[i];
					++carried.missed;
					next[next_count++] = carried;
				} else {
					close_block(open[i]);
				}
			}
		}
		for (size_t j = 0; j < seg_count; ++j) {
			if (!used[j] && next_count < next.size()) {
				next[next_count++] = {segs[j].x0, segs[j].x1, y, y, 0,
				                      segs[j].paper};
			}
		}
		open       = next;
		open_count = next_count;
	}
	for (size_t i = 0; i < open_count; ++i) {
		close_block(open[i]);
	}
}

void window_verify(const uint32_t* source, const int source_width,
                   const int source_height)
{
	uint16_t pointer_x = 0;
	uint16_t pointer_y = 0;
	const bool has_pointer = MOUSEDOS_GetCursorPosition(pointer_x, pointer_y);
	const auto& wp = window_profile_active();

	size_t kept = 0;
	for (size_t i = 0; i < window_rect_count; ++i) {
		WindowRect& window = window_rects[i];
		// 角色选择界面的头像装饰框不是窗口（见 rect_is_portrait_frame）。
		// 之前按窗口登记过的，在这里丢掉，窗口恢复就不会再把高清边框改回 4x。
		if (rect_is_portrait_frame(window.x, window.y, window.width,
		                           window.height)) {
			sea2_trace_event("VERIFY drop portrait %d,%d %dx%d", window.x,
			                 window.y, window.width, window.height);
			continue;
		}
		int exposed    = 0;
		int mismatched = 0;
		// 临时取证（查"关闭资料框后残留低清窗口"后删除）：把纸色采样计数提到
		// 循环顶层，供下面记录每个窗口被保留/丢弃的原因。
		int paper_samples = 0;
		int paper_hits    = 0;
		for (int s = 0; s < WindowBorderSamples; ++s) {
			int sx = 0;
			int sy = 0;
			window_border_point(window, s, sx, sy);
			if (sx < 0 || sy < 0 || sx >= source_width ||
			    sy >= source_height) {
				continue;
			}
			// 登记时就被指针压住的点没有有效签名，永远不参与比对。
			if (window.signature_known[s] == 0) {
				continue;
			}
			if (has_pointer && inside_pointer_box(sx, sy, pointer_x,
			                                      pointer_y)) {
				continue;
			}
			if (window_covered_by_newer(sx, sy, window.order, window.batch)) {
				continue;
			}
			++exposed;
			const auto color = window_color_at(source, source_width,
			                                   source_height, sx, sy);
			if (!colour_close(color, window.signature[s])) {
				++mismatched;
			}
		}

		if (exposed < wp.min_exposed_samples) {
			// 露出的部分太少：既证明不了它在，也证明不了它没了。
			// 保留记录，被压住的像素本来也不会画 HD。
			if (window.hidden_frames < 0xffff) {
				++window.hidden_frames;
			}
			// 小面板（事件提问框 / 是/否框）的边框采样点本来就少，指针或相邻
			// 窗口压住几个点就会落到 keep-hidden。它关闭后若以"露出太少"永久
			// 保留，恢复阶段会一直把该矩形钉成 4 倍原像素（残留低清矩形）。
			// 这类面板内容静态，长时间被压住不是正常状态，给一个保留上限。
			if (window_small_panel_size(window.width, window.height) &&
			    window.hidden_frames >= WindowSmallPanelHiddenFrames) {
				sea2_trace_event("VERIFY drop hidden %d,%d %dx%d hidden=%d",
				                 window.x, window.y, window.width,
				                 window.height, window.hidden_frames);
				continue;
			}
			// 临时取证（查"关闭资料框后残留低清窗口"后删除）：保留原因=露出太少。
			sea2_trace_event("VERIFY keep-hidden %d,%d %dx%d exposed=%d hidden=%d",
					     window.x, window.y, window.width, window.height,
					     exposed, window.hidden_frames);
			window_rects[kept++] = window;
			continue;
		}
		window.hidden_frames = 0;
		// 建筑内不做"与底图差异比例"核验：对话框纸色和港口面板纸色是同一种
		// 米黄，对话框盖上去后差异像素只有字迹和边框（实测 0.9%~4.9%），
		// 任何阈值都落在分布中间，同一块菜单会时而保留、时而丢弃，表现为
		// "有时穿透、有时不穿透"。建筑内窗口只由换场景 / 离开建筑清除；
		// 对话框已经关闭时，window_restore_pixels 里的"与参考相同就保留高清"
		// 会让该区域自动恢复高清，残留矩形不会把面板钉在低清上。
		bool paper_present = false;
		bool paper_lost    = false;
		// 纸色几乎完全消失：这个矩形记录的填充色在画面里已经基本不存在，
		// 说明对应的面板早就关掉了，只是边框采样点恰好还和底图纹理对得上
		// （地图形状、装饰边框）。这种记录若留着，窗口恢复会把整块区域钉在
		// 4 倍原始像素上——也就是"关闭属性框后残留大块低清"。面板还在时纸色
		// 占比至少有百分之十几，1% 的门槛不会误伤。
		if (window.paper != 0) {
			const auto paper_like = [](const uint32_t a, const uint32_t b) {
				int sum = 0;
				for (auto shift = 0; shift < 24; shift += 8) {
					const auto x = static_cast<int>((a >> shift) & 0xff);
					const auto y = static_cast<int>((b >> shift) & 0xff);
					sum += x > y ? x - y : y - x;
				}
				return sum <= 12;
			};
			const int px0 = std::max(0, window.x);
			const int py0 = std::max(0, window.y);
			const int px1 = std::min(source_width, window.x + window.width);
			const int py1 = std::min(source_height, window.y + window.height);
			for (int sy = py0; sy < py1; sy += 2) {
				const auto* row = source + static_cast<size_t>(sy) * source_width;
				for (int sx = px0; sx < px1; sx += 2) {
					++paper_samples;
					if (paper_like(row[sx] & 0x00ffffffu, window.paper)) {
						++paper_hits;
					}
				}
			}
			if (paper_samples >= 64 && paper_hits * 100 < paper_samples) {
				// 纸色几乎完全消失：面板早就关掉了，只是边框采样点恰好还和
				// 底图纹理对得上。丢失计数统一在下面累加，这里只置标志。
				paper_lost = true;
			}
			// 纸面还占两成以上只作为"可能还在"的旁证，不再单独证明窗口存活。
			if (paper_samples >= 64 &&
			    paper_hits * 100 >= paper_samples * 20) {
				paper_present = true;
			}
		}
		// 小面板（事件提问框 / 是/否框）内容静态，开着时边框签名恒等于登记值
		// （实测失配为 0），所以存活条件收紧为"边框不符不超过四成、且纸面仍在
		// 两成以上"。底图上的米黄与纸色相近，不能让"纸色还在"单独给一条已关闭
		// 的记录续命——那会让恢复阶段每帧把该矩形写回 4 倍原像素，表现为底图上
		// 残留一个永不消失的低清矩形。
		const bool small_panel =
		        window_small_panel_size(window.width, window.height);
		// 建筑内带雕刻边框的窗口按形状核验存活，不比对边框颜色：边框花纹
		// 会有调色板轮换/动画，颜色签名会周期失配导致菜单几秒后被误删；
		// 形状（四边雕刻纹连续性）不受颜色变化影响。菜单关闭后原位置变成
		// 面板文字/纸面，四边形状检查失败，仍会正常进入下面的丢失流程。
		const bool shape_check_applies =
		        !small_panel && wp.border_ring_side_min_percent > 0;
		if (shape_check_applies &&
		    window_border_shape_ok(source, source_width, source_height,
		                           window.x, window.y, window.width,
		                           window.height, wp.border_ring_band,
		                           wp.border_ring_side_min_percent)) {
			window.lost_frames = 0;
			// 形状核验通过：窗口还在，清除"形状失败"排除标志，下一帧起
			// 恢复进 force_low（误报时菜单区下一帧即自愈）。
			window.shape_failed = false;
			sea2_trace_event(
			        "VERIFY keep-shape %d,%d %dx%d exp=%d mism=%d paper=%d/%d",
			        window.x, window.y, window.width, window.height, exposed,
			        mismatched, paper_hits, paper_samples);
			window_rects[kept++] = window;
			continue;
		}
		if (shape_check_applies) {
			// 形状核验失败：四边雕刻边框已经没了，是菜单收起的确证，不再
			// 等颜色核验攒满 lost_frames 才 drop。立刻做两件事，配合消除
			// 宽限期的低清底图闪烁：
			// 1) shape_failed —— 本帧起窗口被排除出 force_low（见
			//    window_restore_pixels），颜色核验还在"救回"的宽限帧里
			//    不再无条件写回低清像素；
			// 2) 首个失败帧立即登记"保高清"掩码（不等 drop），矩形内的
			//    残像素从此不被第2层复刻。后续失败帧不重复推送（掩码还在
			//    生效），drop 时的登记保留作兜底并刷新到期时间。
			const bool first_failure = !window.shape_failed;
			window.shape_failed = true;
			if (scene_in_building && first_failure) {
				keep_mask_push(window.x, window.y,
				               window.x + window.width,
				               window.y + window.height);
				sea2_trace_event("KEEPMASK early %d,%d %dx%d n=%zu",
				                 window.x, window.y, window.width,
				                 window.height, keep_mask_count);
			}
		}
		const int mismatch_limit =
		        small_panel ? wp.small_panel_border_mismatch_percent
		                    : wp.border_mismatch_percent;
		const bool paper_ok =
		        !(small_panel && window.paper != 0) || paper_present;
		if (paper_lost || !paper_ok ||
		    mismatched * 100 > exposed * mismatch_limit) {
			++window.lost_frames;
			if (window.lost_frames >= wp.lost_frames) {
				sea2_trace_event(
				        "VERIFY drop border %d,%d %dx%d mismatch=%d/%d limit=%d",
				        window.x, window.y, window.width, window.height,
				        mismatched, exposed, mismatch_limit);
				// 建筑内菜单 drop 之后游戏会在原矩形留下暗色残像素、且不再重画
				// 亮底图：把原菜单矩形登记进"保高清"掩码，之后 Sea2MenuKeepMaskFrames
				// 帧内第2层对掩码内非 forced 像素跳过写回，露出区不再显示暗的
				// 低清残像。建筑外（scene_in_building==false）不登记。
				if (scene_in_building) {
					keep_mask_push(window.x, window.y,
					               window.x + window.width,
					               window.y + window.height);
					sea2_trace_event("KEEPMASK push %d,%d %dx%d n=%zu",
					                 window.x, window.y, window.width,
					                 window.height, keep_mask_count);
				}
				continue;
			}
		} else {
			// 只有"纸色还在、边框也对得上"才允许清零失配计数。纸色已经消失时，
			// 边框恰好和底图对上不能当作"窗口还在"的证据：否则丢失计数每帧被
			// 清零，永远攒不满 WindowLostFrames，关闭后的矩形记录永生成 stale，
			// 对应区域一直留在 window_mask 里不恢复高清——即"残留低清矩形"。
			window.lost_frames = 0;
		}
		// 临时取证（查"关闭资料框后残留低清窗口"后删除）：保留原因=核验通过。
		// present=1 表示纸面仍占两成以上（只对小面板是必要条件）；lost 是连续
		// 丢帧计数。
		sea2_trace_event("VERIFY keep %d,%d %dx%d exp=%d mism=%d paper=%d/%d"
					     " present=%d lost=%d",
				     window.x, window.y, window.width, window.height,
				     exposed, mismatched, paper_hits, paper_samples,
				     paper_present ? 1 : 0, window.lost_frames);
		window_rects[kept++] = window;
	}
	window_rect_count = kept;
	// 是/否框关闭后，写追踪留下的矩形记录会一直压在盒区上：window_restore_pixels
	// 每帧把底图写回 4 倍原像素，盒区内的 frame_map_keep 也被一并否决，表现就是
	// 关框后在底图上残留低清框。检测器已经不再确认这个矩形时立刻删除，不等纸色 /
	// 边框核验（盒压在底图的纸色上时，核验可能永远凑不满丢失帧数）。
	if (!sea2_yesno_rect_known()) {
		size_t pruned = 0;
		for (size_t i = 0; i < window_rect_count; ++i) {
			const auto& window = window_rects[i];
			if (sea2_yesno_rect_close_to(window.x, window.y, window.width,
			                             window.height)) {
				sea2_trace_event("YESNOPRUNE %d,%d %dx%d", window.x, window.y,
				                 window.width, window.height);
				continue;
			}
			window_rects[pruned++] = window;
		}
		window_rect_count = pruned;
	}
}

// 块级帧差：与上一帧逐块比较，把局部变化块合并成矩形候选。写追踪只覆盖
// VGA planar 写入一个漏斗，链式写入 / DMA / 模式切换的绘制它收不到；帧差
// 作为独立信号补上。只处理"局部、非整屏"的变化，并先做一次与
// window_finalize_candidate 同源的纸色 / 边框预判，避免文字刷新、指针移动
// 这类噪音把候选表塞满。
void window_frame_diff_candidates(const uint32_t* source,
                                  const int source_width,
                                  const int source_height)
{
	if (!source || source_width != VgaWidth || source_height != VgaHeight) {
		return;
	}
	const auto& wp = window_profile_active();
	static std::array<uint8_t, FrameDiffLen> changed = {};
	changed.fill(0);
	int changed_blocks = 0;
	if (window_prev_frame_valid) {
		for (int by = 0; by < FrameDiffRows; ++by) {
			const int py = by * FrameDiffBlock;
			for (int bx = 0; bx < FrameDiffCols; ++bx) {
				const int px = bx * FrameDiffBlock;
				int diff     = 0;
				for (int y = 0; y < FrameDiffBlock; ++y) {
					const int yy      = py + y;
					const int yy_down = std::min(yy + 1, source_height - 1);
					const auto* cur =
					        source + static_cast<size_t>(yy) * source_width + px;
					const auto* old =
					        window_prev_frame.data() +
					        static_cast<size_t>(yy) * VgaWidth + px;
					const auto* cur_down =
					        source + static_cast<size_t>(yy_down) * source_width + px;
					const auto* old_down =
					        window_prev_frame.data() +
					        static_cast<size_t>(yy_down) * VgaWidth + px;
					for (int x = 0; x < FrameDiffBlock; ++x) {
						// 只比较"与右邻 / 下邻是否相等"的结构关系位，不比较
						// 颜色：海水波光、淡入淡出只改颜色，关系位不变，不
						// 算帧差；窗口出现会带来新的文字 / 边框结构，关系位
						// 随之改变。
						const int xn = std::min(x + 1, source_width - 1 - px);
						const uint32_t c0 = cur[x] & 0x00ffffffu;
						const uint32_t o0 = old[x] & 0x00ffffffu;
						const bool cur_h = c0 == (cur[xn] & 0x00ffffffu);
						const bool cur_v = c0 == (cur_down[x] & 0x00ffffffu);
						const bool old_h = o0 == (old[xn] & 0x00ffffffu);
						const bool old_v = o0 == (old_down[x] & 0x00ffffffu);
						if (cur_h != old_h || cur_v != old_v) {
							++diff;
						}
					}
				}
				if (diff >= FrameDiffBlockPixelDelta) {
					changed[by * FrameDiffCols + bx] = 1;
					++changed_blocks;
				}
			}
		}
	}
	// 保存本帧供下一次比较：无论本帧是否产生候选都要更新，否则淡入 /
	// 换场景之后的第一帧会把整屏都当成变化。
	for (int y = 0; y < source_height; ++y) {
		std::memcpy(window_prev_frame.data() +
		                    static_cast<size_t>(y) * VgaWidth,
		            source + static_cast<size_t>(y) * source_width,
		            static_cast<size_t>(VgaWidth) * sizeof(uint32_t));
	}
	window_prev_frame_valid = true;

	if (changed_blocks == 0 ||
	    changed_blocks * 100 >= FrameDiffLen * FrameDiffMaxPercent) {
		return;
	}

	struct Block {
		int bx0;
		int bx1;
		int by0;
		int by1;
		// 这一簇真正包含的变化块。包围盒会把 L 形 / 分叉的簇算成一大块。
		WindowBlockMask mask;
	};
	// 变化块转成像素矩形并做快速预判，像窗口才交给候选表。
	const auto emit_block = [&](const Block& b) {
		const int px0 = b.bx0 * FrameDiffBlock;
		const int py0 = b.by0 * FrameDiffBlock;
		const int px1 = (b.bx1 + 1) * FrameDiffBlock - 1;
		const int py1 = (b.by1 + 1) * FrameDiffBlock - 1;
		const int w   = px1 - px0 + 1;
		const int h   = py1 - py0 + 1;
		if (w < wp.min_width || h < wp.min_height ||
		    w * h < wp.min_area) {
			return;
		}
		// 细长条是文字行 / 分隔线，不是窗口。
		if (w > h * 8 || h > w * 8) {
			return;
		}
		if (w * h * 100 > VgaWidth * VgaHeight * FrameDiffMaxRectPercent) {
			return;
		}
		int paper_percent = 0;
		const uint32_t paper = window_paper_color(
		        source, source_width, source_height, px0, py0, w, h,
		        paper_percent);
		int ring_percent = 0;
		int weakest_side = 0;
		window_ring_stats(source, source_width, source_height, px0, py0, w, h,
		                  paper, ring_percent, weakest_side);
		const bool strong_ring =
		        ring_percent >= wp.ring_min_percent &&
		        (weakest_side >= wp.ring_side_min_percent ||
		         ring_percent >= wp.ring_strong_percent) &&
		        paper_percent >= wp.ring_only_paper_min_percent;
		if (paper_percent < wp.paper_min_percent && !strong_ring) {
			return;
		}
		sea2_trace_event("FRAMEDIFF %d,%d %dx%d paper=%d ring=%d weak=%d",
		                 px0, py0, w, h, paper_percent, ring_percent,
		                 weakest_side);
		window_merge_candidate(px0, py0, px1, py1, &b.mask);
	};

	std::array<Block, 16> open = {};
	size_t open_count          = 0;
	for (int by = 0; by < FrameDiffRows; ++by) {
		struct Run {
			int x0;
			int x1;
		};
		std::array<Run, 16> runs = {};
		size_t run_count         = 0;
		int bx                   = 0;
		while (bx < FrameDiffCols) {
			if (!changed[by * FrameDiffCols + bx]) {
				++bx;
				continue;
			}
			const int start = bx;
			while (bx < FrameDiffCols && changed[by * FrameDiffCols + bx]) {
				++bx;
			}
			if (run_count < runs.size()) {
				runs[run_count++] = {start, bx - 1};
			}
		}
		std::array<Block, 16> next = {};
		size_t next_count          = 0;
		std::array<bool, 16> used  = {};
		for (size_t i = 0; i < open_count; ++i) {
			bool extended = false;
			for (size_t j = 0; j < run_count; ++j) {
				if (used[j]) {
					continue;
				}
				const int overlap = std::min(runs[j].x1, open[i].bx1) -
				                    std::max(runs[j].x0, open[i].bx0) + 1;
				const int narrower =
				        std::min(runs[j].x1 - runs[j].x0 + 1,
				                 open[i].bx1 - open[i].bx0 + 1);
				if (overlap > 0 && overlap * 100 >= narrower * 50) {
					used[j]     = true;
					open[i].bx0 = std::min(open[i].bx0, runs[j].x0);
					open[i].bx1 = std::max(open[i].bx1, runs[j].x1);
					open[i].by1 = by;
					for (int cell = runs[j].x0; cell <= runs[j].x1; ++cell) {
						open[i].mask.set(by * FrameDiffCols + cell);
					}
					if (next_count < next.size()) {
						next[next_count++] = open[i];
					}
					extended = true;
					break;
				}
			}
			if (!extended) {
				emit_block(open[i]);
			}
		}
		for (size_t j = 0; j < run_count; ++j) {
			if (!used[j] && next_count < next.size()) {
				auto& block = next[next_count++];
				block.bx0   = runs[j].x0;
				block.bx1   = runs[j].x1;
				block.by0   = by;
				block.by1   = by;
				for (int cell = runs[j].x0; cell <= runs[j].x1; ++cell) {
					block.mask.set(by * FrameDiffCols + cell);
				}
			}
		}
		open       = next;
		open_count = next_count;
	}
	for (size_t i = 0; i < open_count; ++i) {
		emit_block(open[i]);
	}
}

void window_update(const uint32_t* source, const int source_width,
                   const int source_height)
{
	// 诊断构建（定案后回收）：在并进累积图并清 dirty 之前快照，
	// 供绘制/恢复阶段识别本帧转场重画（诊断门控）。
	frame_writes_seen = vga_write_dirty;
	if (!hd_enabled || source_width != VgaWidth || source_height != VgaHeight) {
		return;
	}
	++sea2_hd_frame_index;
	sea2_trace_event("FRAME scene=%d building=%d fading=%d dirty=%d",
	                 static_cast<int>(sea2_scene), scene_in_building ? 1 : 0,
	                 screen_fading ? 1 : 0, vga_write_dirty ? 1 : 0);

	// 块级帧差：与写追踪互补的脏区信号。淡入淡出期间整屏都在变，
	// 不作为窗口来源。
	if (!screen_fading) {
		window_frame_diff_candidates(source, source_width, source_height);
	}

	// 候选年龄 / 稳定确认 / 累积批次的时序同样由场景 profile 给出：
	// 建筑内菜单整块一次性画完，压到 1 帧；通用场景维持原有防抖。
	const auto& wp = window_profile_active();
	const uint32_t still_batches_needed = wp.accum_still_batches;
	const int age_needed = wp.candidate_age;
	const uint32_t stable_frames_needed = wp.candidate_stable_frames;
	if (vga_write_dirty) {
		// 把本批写入并进累积图。整块界面画完后（连续几批没有新字节）再
		// 一次性切矩形，这样 8 行高的横带也能拼成完整的窗口。
		bool grew = false;
		for (size_t i = 0; i < vga_write_accum.size(); ++i) {
			const auto merged = static_cast<uint8_t>(vga_write_accum[i] |
			                                         vga_write_planes[i]);
			if (merged != vga_write_accum[i]) {
				vga_write_accum[i] = merged;
				grew               = true;
			}
		}
		vga_write_planes.fill(0);
		vga_write_dirty = false;
		++vga_write_accum_batches;
		// 记下本批的指针位置：鼠标每移动一次箭头就重画一次，旧位置背景恢复与
		// 新位置箭头绘制都落进累积图。建筑内的 force_low 写入循环按这个环排除
		// 拖尾，右侧高清面板才不会跟着鼠标扫过的路径掉回低清。
		uint16_t trail_x = 0;
		uint16_t trail_y = 0;
		if (MOUSEDOS_GetCursorPosition(trail_x, trail_y)) {
			pointer_trail_ring[pointer_trail_head] = {trail_x, trail_y};
			pointer_trail_head =
			        (pointer_trail_head + 1) % WindowAccumMaxBatches;
			if (pointer_trail_count < WindowAccumMaxBatches) {
				++pointer_trail_count;
			}
		}
		if (grew) {
			vga_write_accum_still = 0;
		} else {
			++vga_write_accum_still;
		}
		if (vga_write_accum_still >= still_batches_needed ||
		    vga_write_accum_batches >= WindowAccumMaxBatches) {
			window_extract_write_rects(vga_write_accum.data(), source,
			                           source_width, source_height);
			vga_write_accum.fill(0);
			vga_write_accum_batches = 0;
			vga_write_accum_still   = 0;
			pointer_trail_head  = 0;
			pointer_trail_count = 0;
		}
	}
	for (auto& candidate : window_candidates) {
		if (!candidate.used) {
			continue;
		}
		// 矩形本帧长大过：稳定计数已在合并时归零，这里只清标记。
		if (candidate.resized != 0) {
			candidate.resized = 0;
		} else if (candidate.stable_frames < 0xff) {
			++candidate.stable_frames;
		}
		++candidate.age;
		if (candidate.age < age_needed) {
			continue;
		}
		if (candidate.stable_frames < stable_frames_needed) {
			// 还在展开 / 收起：先不登记；变了太久就丢掉，别占着候选表。
			if (candidate.age >= WindowCandidateMaxAge) {
				candidate.used = false;
			}
			continue;
		}
		const WindowAccept accept =
		        window_finalize_candidate(candidate, source, source_width,
		                                  source_height);
		sea2_trace_event(
		        "CAND %d,%d %dx%d accept=%s retries=%u age=%u stable=%u",
		        candidate.x0, candidate.y0, candidate.x1 - candidate.x0 + 1,
		        candidate.y1 - candidate.y0 + 1,
		        accept == WindowAccept::Registered
		                ? "registered"
		                : (accept == WindowAccept::Retry ? "retry" : "reject"),
		        static_cast<unsigned>(candidate.reject_count),
		        static_cast<unsigned>(candidate.age),
		        static_cast<unsigned>(candidate.stable_frames));
		// 画面层面暂时不达标（淡入 / 逐带上色仍在进行）时保留候选，
		// 用后续几帧的新画面重试，避免整块菜单被永久漏掉；结构性拒绝
		// 或重试次数超限才彻底丢弃。
		if (accept == WindowAccept::Retry &&
		    candidate.reject_count < wp.candidate_retry_limit) {
			++candidate.reject_count;
			continue;
		}
		candidate.used = false;
	}
	// 淡出、淡入期间颜色整体在变，这时核对边框只会误伤记录。
	if (!screen_fading) {
		window_verify(source, source_width, source_height);
	}
}

// 把所有窗口矩形内的像素恢复成游戏的 4x 原始像素。这一步放在第1层底图与
// 第2层立绘之后、第3层（计算器）与文字之前，于是层次自下而上覆盖：
//   - 窗口盖住的 HD 图形被整体撤掉，不会透出来；
//   - 窗口内后画的文字 / 第3层仍然走正常的高清替换；
//   - 被新窗口部分遮住时，只有被遮住的那块恢复，露出的部分照常高清。
//
// 覆盖是无条件的：只看"游戏这一帧有没有重画这一格"，不看第1层自己画了
// 什么；拿低层的标记挡住第2层就等于让低层否决高层，属性面板的纸面会因此
// 透出高清地图（穿透）。
#pragma endregion

// ============================================================================
// 模块 13 · 窗口恢复、分层合成与指针出口
// window_restore_pixels 及其后的分层合成：窗口恢复 → 立绘 → 文字 → 是否框
// → 指针。这是每帧最终的合成出口。
// ============================================================================
#pragma region Module 13 - Window restore and composite output
void window_restore_pixels(const uint32_t* source, const int source_width,
                           const int source_height, uint32_t* destination,
                           const int destination_pitch,
                           const bool restore_whole_frame,
                           const bool building_overlay)
{
	// 窗口是多批写入累积出来的，写追踪会把一块完整面板拆成上下几个候选，
	// 相邻候选之间常留下一条 16px 的窄缝（面板的标题带 / 数值带在累积图里
	// 没有足够的字节连成一块）。逐矩形恢复时这条缝不被任何矩形覆盖，
	// 第1层画在那里的高清底图就漏在面板上，表现就是面板里透出一条横带。
	// 因此先把所有要恢复的窗口并成一个包围盒，逐像素判定，缝隙也在盒内。
	int bx0 = VgaWidth;
	int by0 = VgaHeight;
	int bx1  = 0;
	int by1  = 0;
	bool any = false;
	for (size_t i = 0; i < window_rect_count; ++i) {
		const auto& window = window_rects[i];
		// 比最近一次整屏框体重绘更早批次的写入已经被覆盖，不必恢复；同一批
		// 里的窗口（批次号等于基准）在框体之后绘制，仍然要恢复。
		if (frame_base_known && window.batch < frame_base_batch) {
			continue;
		}
		// 本帧判定这块其实只是框体自己重画的一片：高清已经画上去了，
		// 不能再按窗口恢复成 4 倍原始像素。
		if (window_occludes_valid && window_occludes[i] == 0) {
			continue;
		}
		// 是/否框是第4层覆盖物：高清素材整块不透明、最后绘制，盒内根本不需要
		// 恢复成游戏像素。把它并进恢复包围盒，只会把盒区连同写追踪的 8 像素
		// 格子边界一起写回 4 倍原像素（开框时周边一圈、关框后残留低清框）。
		if (sea2_yesno_rect_close_to(window.x, window.y, window.width,
		                             window.height)) {
			continue;
		}
		bx0 = std::min(bx0, std::max(0, window.x));
		by0 = std::min(by0, std::max(0, window.y));
		bx1 = std::max(bx1, std::min(source_width, window.x + window.width));
		by1 = std::max(by1, std::min(source_height, window.y + window.height));
		any = true;
	}
	// 面板展开 / 收起途中是一帧画一条横带：写追踪还没攒够批次切出完整窗口，
	// window_rects 里暂时没有这块（或只有半截）。此时直接用"当前累积写入图"
	// 的包围盒补上，让面板在动画过程中也被覆盖，而不是等它画完才恢复。
	if (vga_write_accum_batches > 0) {
		for (int y = 0; y < WindowWriteRows; ++y) {
			const auto* row = vga_write_accum.data() + y * WindowWriteColumns;
			for (int c = 0; c < WindowWriteColumns; ++c) {
				if (row[c] == 0) {
					continue;
				}
				// 盒区里的写入格子不并进恢复范围：是/否框在最后绘制，
				// 盒内不需要恢复成游戏像素，并进来只会把盒区写回 4 倍原像素。
				if (sea2_yesno_rect_known() &&
				    c * 8 >= sea2_yesno_rect_x &&
				    c * 8 + 8 <= sea2_yesno_rect_x + sea2_yesno_rect_w &&
				    y >= sea2_yesno_rect_y &&
				    y < sea2_yesno_rect_y + sea2_yesno_rect_h) {
					continue;
				}
				bx0 = std::min(bx0, c * 8);
				bx1 = std::max(bx1, c * 8 + 8);
				by0 = std::min(by0, y);
				by1 = std::max(by1, y + 1);
				any = true;
			}
		}
	}
	// 资料框的窗口跟踪不可靠：框体是带状擦除动画，外框还被六固定头像的
	// 装饰框切过。只要资料框还在屏上（立绘刚画过，或本帧仍能认到纸面），
	// 就把整块矩形并进来，靠逐像素的"游戏这一帧真的重画过才恢复"判定，
	// 保证纸面始终压住底图，展开 / 收起过程也不例外。
	// 资料框只按本帧纸面扫描给出的实际范围恢复（开合动画期间纸面比整个矩形
	// 小，整块矩形全并进来会把还没被纸面盖住的底图提前退回原像素）。外扩量
	// 大于 inside_profile_dialog 的外扩量（16 > 8）：被取消外框保护的像素全部
	// 落在恢复范围里，恢复边界外侧仍是受保护的高清外框，不会忽明忽暗。
	{
		int px0 = 0;
		int py0 = 0;
		int px1 = 0;
		int py1 = 0;
		if (profile_dialog_rect(px0, py0, px1, py1,
		                        ProfileDialogRestoreGuard)) {
			bx0 = std::min(bx0, px0);
			by0 = std::min(by0, py0);
			bx1 = std::max(bx1, px1);
			by1 = std::max(by1, py1);
			any = true;
		}
	}
	if (restore_whole_frame) {
		// 港口整幅框体：不再依赖"对话框有没有被写追踪登记成窗口"。整屏逐像素
		// 比较即可——与参考底图相同的格子保留高清，不同的格子就是游戏这一帧
		// 真正画上去的内容（对话框、菜单、滚动的地图），一律退回游戏原像素。
		// 透明区域本来就只有 4 倍原始像素，写回去看不出差别。
		bx0 = 0;
		by0 = 0;
		bx1 = source_width;
		by1 = source_height;
		any = true;
	}
	// 建筑内：把右侧面板上被识别出来的文字格一并并进恢复范围。游戏在面板上
	// 后画出来的菜单 / 数值，字格位置可能落在写追踪登记的窗口矩形之外一点点
	// （面板上下留白、分隔缝），只恢复窗口矩形会漏掉这些格子，底层高清面板
	// （已烘焙的标签 / 示例数值）就从缝里透出来。字格是"游戏这一帧真的写字了"
	// 的直接证据，把它们的矩形也纳入，窗口边界不再靠猜。
	if (building_overlay) {
		for (const auto& cell : text_cells) {
			// 只采信当前画面仍能读到的字格。text_cells 会跨帧保留记录，
			// 退出建筑 / 关闭菜单后若继续拿旧记录强制恢复，那一块就会永远
			// 被钉在低清上。
			if (!cell.seen_this_frame || cell.x < 440) {
				continue;  // 只并入右侧面板，左/中部的字格不扩大恢复范围
			}
			const int cx0 = static_cast<int>(cell.x);
			const int cy0 = static_cast<int>(cell.y) + ContentYOffset;
			const int cx1 = std::min(source_width, cx0 + TextGlyphWidth);
			const int cy1 = std::min(source_height, cy0 + TextGlyphHeight);
			if (cx1 <= cx0 || cy1 <= cy0) {
				continue;
			}
			bx0 = std::min(bx0, std::max(0, cx0));
			by0 = std::min(by0, std::max(0, cy0));
			bx1 = std::max(bx1, cx1);
			by1 = std::max(by1, cy1);
			any = true;
		}
	}
	if (!any) {
		return;
	}
	// The portraits the composite loop painted this frame are HD art and must
	// survive the restore: both the six fixed boxes of the character selection
	// screen and a portrait shown inside a dialog. Only pixels the game really
	// drew over (covered: pointer / text / a newer window) are restored.
	//
	// The decorative frames around the six fixed boxes are part of the
	// background picture, so a hover repaint of the ring must not drop them to
	// 4x. That protection only applies while the ring is actually exposed: when
	// a real dialog covers the ring (a character profile window, for example),
	// keeping it HD would paint the ring over the dialog.
	//
	// 这些保护原先写在逐像素循环里：每遇到一个被游戏重画过的像素，就遍历一次
	// draw_commands（装饰外框还要再遍历一次 window_rects）。面板打开时这是
	// 640x400 的像素乘以命令数再乘以窗口数，是港口场景最重的一段。现在先把
	// "需要保留高清"的像素整体算成一张位图，逐像素循环里只查一位。
	constexpr int PortraitGuardSlack = 2;
	bx0 = std::max(0, bx0);
	by0 = std::max(0, by0);
	bx1 = std::min(source_width, bx1);
	by1 = std::min(source_height, by1);
	if (bx1 <= bx0 || by1 <= by0) {
		return;
	}
	// 角色选择界面每帧记一次恢复范围：右侧竖条这类"只在某几帧忽明忽暗"的
	// 问题，靠这个能看出是范围在跳还是像素判定在跳。
	if (portrait_scene_active) {
		sea2_trace_event("RESTORE %d,%d %dx%d profile=%d paper=%d accum=%d",
		                 bx0, by0, bx1 - bx0, by1 - by0,
		                 (profile_dialog_open() ||
		                  profile_dialog_paper_on_screen)
		                         ? 1
		                         : 0,
		                 profile_dialog_paper_on_screen ? 1 : 0,
		                 static_cast<int>(vga_write_accum_batches));
	}
	const int box_width  = bx1 - bx0;
	const int box_height = by1 - by0;
	const size_t box_pixels = static_cast<size_t>(box_width) * box_height;
	static std::vector<uint8_t> art_kept;
	art_kept.assign(box_pixels, 0);
	{
		// 真实窗口（非装饰框、未失效、本帧仍遮挡）的逐像素掩码，只在外框
		// 判定需要时才建立。
		static std::vector<uint8_t> real_window_mask;
		bool any_real_window = false;
		if (portrait_scene_active) {
			real_window_mask.assign(box_pixels, 0);
			for (size_t i = 0; i < window_rect_count; ++i) {
				const auto& window = window_rects[i];
				if (window.lost_frames != 0) {
					continue;
				}
				if (frame_base_known && window.batch < frame_base_batch) {
					continue;
				}
				if (window_occludes_valid && window_occludes[i] == 0) {
					continue;
				}
				// 悬停 / 选中头像时重画的那圈装饰框不是窗口，不能拿它否决自己。
				if (rect_is_portrait_frame(window.x, window.y, window.width,
				                           window.height)) {
					continue;
				}
				const int wx0 = std::max(bx0, std::max(0, window.x));
				const int wy0 = std::max(by0, std::max(0, window.y));
				const int wx1 = std::min(
				        bx1, std::min(source_width, window.x + window.width));
				const int wy1 = std::min(
				        by1, std::min(source_height, window.y + window.height));
				if (wx1 <= wx0 || wy1 <= wy0) {
					continue;
				}
				for (int y = wy0; y < wy1; ++y) {
					auto* row = real_window_mask.data() +
					            static_cast<size_t>(y - by0) * box_width;
					std::fill(row + (wx0 - bx0), row + (wx1 - bx0),
					          static_cast<uint8_t>(1));
				}
				any_real_window = true;
			}
		}
		const bool dialog_on_screen =
		        profile_dialog_open() || profile_dialog_paper_on_screen;
		for (const auto& command : draw_commands) {
			if (!command.painted_last) {
				continue;
			}
			const int px = static_cast<int>(command.x);
			const int py = static_cast<int>(command.y) + ContentYOffset;
			// 本体：六固定框与对话框里的立绘都要保护。被窗口 / 指针盖住的
			// 像素不保护（covered），交给游戏原像素。
			const int cx0 = std::max(bx0, px);
			const int cy0 = std::max(by0, py);
			const int cx1 = std::min(bx1, px + Kao64Width);
			const int cy1 = std::min(by1, py + Kao64Height);
			for (int y = cy0; y < cy1; ++y) {
				auto* keep = art_kept.data() +
				             static_cast<size_t>(y - by0) * box_width;
				const auto* covered_row = command.covered.data() +
				        static_cast<size_t>(y - py) * Kao64Width;
				for (int x = cx0; x < cx1; ++x) {
					if (covered_row[x - px] == 0) {
						keep[x - bx0] = 1;
					}
				}
			}
			// 装饰外框只属于六固定头像（底图的一部分），且只有没人盖住时才
			// 保留高清；否则资料框之类的窗口上面会透出一条外框。
			if (!portrait_scene_active || !is_scene_portrait_box(command)) {
				continue;
			}
			const int left = px - PortraitFrameLeft - PortraitGuardSlack;
			const int top  = py - PortraitFrameTop - PortraitGuardSlack;
			const int right =
			        px + Kao64Width + PortraitFrameRight + PortraitGuardSlack;
			const int bottom =
			        py + Kao64Height + PortraitFrameBottom + PortraitGuardSlack;
			const int rx0 = std::max(bx0, left);
			const int ry0 = std::max(by0, top);
			const int rx1 = std::min(bx1, right);
			const int ry1 = std::min(by1, bottom);
			for (int y = ry0; y < ry1; ++y) {
				auto* keep = art_kept.data() +
				             static_cast<size_t>(y - by0) * box_width;
				const auto* wrow = any_real_window
				                           ? real_window_mask.data() +
				                                     static_cast<size_t>(y - by0) *
				                                             box_width
				                           : nullptr;
				for (int x = rx0; x < rx1; ++x) {
					// 本体已按 covered 处理过：被盖住的像素不能因为外框再被保护。
					if (x >= px && x < px + Kao64Width && y >= py &&
					    y < py + Kao64Height) {
						continue;
					}
					if (dialog_on_screen && inside_profile_dialog(x, y)) {
						continue;
					}
					if (wrow != nullptr && wrow[x - bx0] != 0) {
						continue;
					}
					keep[x - bx0] = 1;
				}
			}
		}
	}
	// 建筑内使用两种掩码：真实窗口 / 当前写入区无条件退回游戏像素，防止
	// 底图文字穿透；当前文字格只取消 frame_map_keep 的误保护，仍允许
	// src == 参考时保留高清，避免旧文字格把退出后的底图永久钉成低清。
	// 立绘 / 内景高清美术（hd_art / keep）仍然保留，不在窗口里被误擦。
	static std::vector<uint8_t> force_low;
	static std::vector<uint8_t> override_keep;
	// 强制区里"与参考底图相同"的像素不能抄 source（那就是原图繁体字），
	// 统一用所在窗口的纸色覆盖。纸色每个窗口只算一次，不再依赖局部抖动
	// 相位，因此同一块菜单不会时而找得到纸色、时而找不到。
	static std::vector<uint32_t> force_color;
	force_low.clear();
	override_keep.clear();
	force_color.clear();
	if (building_overlay) {
		force_low.assign(box_pixels, 0);
		override_keep.assign(box_pixels, 0);
		force_color.assign(box_pixels, 0);
		const auto fill_color = [&](int rx0, int ry0, int rx1, int ry1,
		                            const uint32_t color) {
			rx0 = std::max(bx0, rx0);
			ry0 = std::max(by0, ry0);
			rx1 = std::min(bx1, rx1);
			ry1 = std::min(by1, ry1);
			if (rx1 <= rx0 || ry1 <= ry0) {
				return;
			}
			for (int y = ry0; y < ry1; ++y) {
				auto* row = force_color.data() +
				            static_cast<size_t>(y - by0) * box_width;
				std::fill(row + (rx0 - bx0), row + (rx1 - bx0), color);
			}
		};
		// 窗口内"与底图不同、且是纸色"的最常见颜色，就是这个对话框的纸面。
		// 抖动填充下它一定存在；取样步长 2 已足够，开销与窗口面积成正比。
		const auto window_paper = [&](const WindowRect& w) -> uint32_t {
			std::array<uint32_t, 8> colors = {};
			std::array<int, 8> counts      = {};
			int used = 0;
			const int x0 = std::max(bx0, w.x);
			const int y0 = std::max(by0, w.y);
			const int x1 = std::min(bx1, w.x + w.width);
			const int y1 = std::min(by1, w.y + w.height);
			for (int y = y0; y < y1; y += 2) {
				const auto* srow = source + static_cast<size_t>(y) * source_width;
				const auto* rrow =
				        &frame_reference_low[static_cast<size_t>(y) * VgaWidth];
				const auto* vrow =
				        &frame_reference_valid[static_cast<size_t>(y) * VgaWidth];
				for (int x = x0; x < x1; x += 2) {
					if (vrow[x] == 0) {
						continue;
					}
					const uint32_t c = srow[x] & 0x00ffffffu;
					if (c == (rrow[x] & 0x00ffffffu) || !style_paper_like(c)) {
						continue;
					}
					int i = 0;
					while (i < used && colors[i] != c) {
						++i;
					}
					if (i == used) {
						if (used >= static_cast<int>(colors.size())) {
							continue;
						}
						colors[used] = c;
						counts[used] = 0;
						++used;
					}
					++counts[i];
				}
			}
			int best = -1;
			for (int i = 0; i < used; ++i) {
				if (best < 0 || counts[i] > counts[best]) {
					best = i;
				}
			}
			return best < 0 ? 0u : colors[best];
		};
		const auto fill_rect = [&](std::vector<uint8_t>& mask, int rx0, int ry0,
		                           int rx1, int ry1, const uint8_t marker) {
			rx0 = std::max(bx0, rx0);
			ry0 = std::max(by0, ry0);
			rx1 = std::min(bx1, rx1);
			ry1 = std::min(by1, ry1);
			if (rx1 <= rx0 || ry1 <= ry0) {
				return;
			}
			for (int y = ry0; y < ry1; ++y) {
				auto* row =
				        mask.data() + static_cast<size_t>(y - by0) * box_width;
				std::fill(row + (rx0 - bx0), row + (rx1 - bx0), marker);
			}
		};
		for (size_t i = 0; i < window_rect_count; ++i) {
			const auto& window = window_rects[i];
			// lost_frames != 0（宽限帧）与 shape_failed（形状核验失败、菜单
			// 正在收起）的窗口都排除出强制区：收起宽限期内不能再无条件写回
			// 低清像素。shape_failed 窗口的矩形已被"保高清"掩码覆盖，掩码内
			// 非强制像素跳过写回、保留第1层高清。
			if (window.lost_frames != 0 || window.shape_failed) {
				continue;
			}
			if (frame_base_known && window.batch < frame_base_batch) {
				continue;
			}
			if (window_occludes_valid && window_occludes[i] == 0) {
				continue;
			}
			if (rect_is_portrait_frame(window.x, window.y, window.width,
			                           window.height)) {
				continue;
			}
			const uint32_t paper = window_paper(window);
			fill_rect(force_low, window.x, window.y, window.x + window.width,
			          window.y + window.height, 2);
			if (paper != 0) {
				fill_color(window.x, window.y, window.x + window.width,
				           window.y + window.height, paper);
			}
		}
		for (const auto& cell : text_cells) {
			// 只采信当前画面仍能读到的字格。text_cells 会跨帧保留记录，
			// 退出建筑 / 关闭菜单后若继续拿旧记录强制恢复，那一块就会永远
			// 被钉在低清上。
			if (!cell.seen_this_frame || cell.x < 440) {
				continue;
			}
			const int cx0 = static_cast<int>(cell.x);
			const int cy0 = static_cast<int>(cell.y) + ContentYOffset;
			fill_rect(override_keep, cx0, cy0, cx0 + TextGlyphWidth,
			          cy0 + TextGlyphHeight, 1);
		}
		// 菜单正在逐带绘制时，窗口可能还没登记完整；当前写入图就是最直接
		// 的窗口证据。右侧正在写入的格子立即纳入恢复，顶部那一小条不用再
		// 等下一批静止后才被覆盖，因此快速切窗也不会在顶边留下穿透。
		//
		// 例外：鼠标箭头不是窗口内容（最终由 draw_pointer_overlay 统一贴回）。
		// 指针每移动一次，驱动或游戏就在旧位置恢复背景、在新位置画箭头，这些
		// 写入同样落进 vga_write_accum；鼠标持续移动时累积图最多滞留
		// WindowAccumMaxBatches 批（still 恒为 0），鼠标停下后累积图还会冻结
		// 在拖尾上。若不排除，建筑内鼠标悬停右侧面板时，扫过的格子就会成片掉回
		// 4 倍原图。这里把整个指针拖尾环（与累积图同生命周期，flush / 换场景
		// 时同清）的指针框并集排除在 force_low 之外；当前驱动位置也一并核对，
		// 覆盖上次合并之后鼠标又移动过的情况。
		const auto ptr_box_covers_cell = [](const int px, const int py,
		                                    const int cx0, const int cy) {
			const int left = px - PointerBoxSlack;
			const int top  = py - PointerBoxSlack;
			return cx0 < left + PointerBoxWidth && cx0 + 8 > left &&
			       cy >= top && cy < top + PointerBoxHeight;
		};
		uint16_t now_x = 0;
		uint16_t now_y = 0;
		const bool have_now = MOUSEDOS_GetCursorPosition(now_x, now_y);
		for (int wy = 0; wy < WindowWriteRows; ++wy) {
			const auto* row = vga_write_accum.data() + wy * WindowWriteColumns;
			for (int wc = 0; wc < WindowWriteColumns; ++wc) {
				if (row[wc] == 0 || wc * 8 < 440) {
					continue;
				}
				const int cx0 = wc * 8;
				bool trail_covered = false;
				for (uint32_t t = 0; t < pointer_trail_count; ++t) {
					trail_covered = ptr_box_covers_cell(
					        static_cast<int>(pointer_trail_ring[t].x),
					        static_cast<int>(pointer_trail_ring[t].y),
					        cx0, wy);
					if (trail_covered) {
						break;
					}
				}
				if (!trail_covered && have_now &&
				    ptr_box_covers_cell(static_cast<int>(now_x),
				                        static_cast<int>(now_y), cx0, wy)) {
					trail_covered = true;
				}
				if (trail_covered) {
					continue;
				}
				fill_rect(force_low, cx0, wy, cx0 + 8, wy + 1, 1);
			}
		}
	}
	const bool have_force = !force_low.empty();
	const bool have_override = !override_keep.empty();
	const bool have_color = !force_color.empty();
	// 第2层诊断（临时插桩，Bug 2 定案后移除）：整屏恢复模式下第1层在菜单区
	// 画的是高清（LOWRES 看不到问题），写回低清发生在这里。统计每个 16x16
	// 块被写回的像素数（RESTB），并在原菜单矩形内抽样 src/ref 像素值
	// （RESTPIX），用来判定"游戏重画的像素与参考图差在哪"。
	const bool restore_diag =
	        sea2_scene == Sea2Scene::Port && !scene_in_building;
	constexpr int RestBlockW = VgaWidth / 16;
	constexpr int RestBlockH = VgaHeight / 16;
	std::array<uint16_t, RestBlockW * RestBlockH> rest_back = {};
	struct RestPixSample {
		int x;
		int y;
		uint32_t src;
		uint32_t ref;
	};
	static constexpr int RestPixCap = 48;
	std::array<RestPixSample, RestPixCap> rest_pix = {};
	int rest_pix_count = 0;
	uint32_t rest_total = 0;
	uint32_t keep_mask_hit_total = 0;
	// RESTD 诊断（定案后回收）：本次调用真正写回低清的像素数，
	// 无条件计数（restore_diag 不含建筑帧，借不到它的计数）。
	uint32_t rest_wrote_total = 0;
	for (int y = by0; y < by1; ++y) {
		const uint32_t* src_row =
		        source + static_cast<size_t>(y) * source_width;
		const auto* keep_row = art_kept.data() +
		                       static_cast<size_t>(y - by0) * box_width;
		const auto* valid_row =
		        &frame_reference_valid[static_cast<size_t>(y) * VgaWidth];
		const auto* ref_row =
		        &frame_reference_low[static_cast<size_t>(y) * VgaWidth];
		const auto* map_keep_row =
		        &frame_map_keep[static_cast<size_t>(y) * VgaWidth];
		const auto* hd_art_row =
		        &frame_hd_art[static_cast<size_t>(y) * VgaWidth];
		uint32_t* dst_rows[HdScale] = {};
		for (int dy = 0; dy < HdScale; ++dy) {
			dst_rows[dy] = destination +
			               (static_cast<size_t>(y) * HdScale + dy) *
			                       destination_pitch;
		}
		const auto* force_row =
		        have_force ? force_low.data() +
		                             static_cast<size_t>(y - by0) * box_width
		                   : nullptr;
		const auto* override_row =
		        have_override ? override_keep.data() +
		                                static_cast<size_t>(y - by0) * box_width
		                      : nullptr;
		const auto* color_row =
		        have_color ? force_color.data() +
		                             static_cast<size_t>(y - by0) * box_width
		                   : nullptr;
		for (int x = bx0; x < bx1; ++x) {
			const bool forced = force_row != nullptr && force_row[x - bx0] != 0;
			const bool dialog_pixel =
			        force_row != nullptr && force_row[x - bx0] == 2;
			const bool same_reference =
			        valid_row[x] != 0 &&
			        (src_row[x] & 0x00ffffffu) ==
			                (ref_row[x] & 0x00ffffffu);
			const bool overridden =
			        override_row != nullptr && override_row[x - bx0] != 0;
			// 真实窗口 / 当前写入区无条件退回游戏像素，包括 src == 参考的
			// 地方。穿透的原底图文字正是在这种"游戏没改写参考像素"的位置
			// 被保留下来的；菜单还在时不能再靠颜色或参考相等保留高清。
			if (!forced) {
				// "保高清"掩码命中（建筑内菜单刚 drop，矩形内是暗色残像素）：
				// 跳过写回，保留第1层高清底图。放在参考判定之前——残像素正是
				// "valid 且 ≠ 参考"的情形，只有掩码能拦住它被复刻。
				if (keep_mask_active_at(x, y)) {
					++keep_mask_hit_total;
					continue;
				}
				// 参考缺失：这一格不在底图快照覆盖范围内，无从判断游戏有没有
				// 重画，保留第1层已经画好的高清。
				if (valid_row[x] == 0) {
					continue;
				}
				// 非强制区与参考底图相同：高清保留。当前文字格也走这条，
				// 所以关闭菜单 / 退出建筑后不会被旧文字格一直钉在低清。
				if (same_reference) {
					continue;
				}
			}
			// 底图自己在动（海面波浪、调色板轮转）：是底图而不是窗口内容。
			// 全屏恢复模式下不再采信。建筑内真实窗口、当前写入与文字格都
			// 跳过 map_keep，因为它会把覆盖物纸色误当成底图保留下来。
			if (!restore_whole_frame && !forced && !overridden &&
			    map_keep_row[x] != 0) {
				continue;
			}
			// 内景小画等整块高清美术：必须保留，不能退回 4 倍原始像素。
			if (hd_art_row[x] != 0) {
				continue;
			}
			// 六固定头像本体与装饰外框是游戏美术，悬停 / 选中重画外框时
			// 不能被写追踪的包围盒顺手改回 4 倍原始像素。
			if (keep_row[x - bx0] != 0) {
				continue;
			}
			if (restore_diag) {
				// 这一格最终被写回低清（valid 且 src != ref，且不在任何
				// 保留掩码里）。记块计数；原菜单矩形内再抽样像素值。
				const int blk = (y / 16) * RestBlockW + x / 16;
				if (blk >= 0 && blk < RestBlockW * RestBlockH) {
					++rest_back[blk];
				}
				++rest_total;
				if (rest_pix_count < RestPixCap && x >= 237 && x < 482 &&
				    y >= 45 && y < 178) {
					rest_pix[rest_pix_count++] = {
						x,
						y,
						src_row[x] & 0x00ffffffu,
						ref_row[x] & 0x00ffffffu};
				}
			}
			uint32_t color = src_row[x] & 0x00ffffffu;
			if (dialog_pixel && same_reference) {
				// 菜单纸面是抖动填充，会漏掉底图原有的字形像素；这些像素与
				// 参考完全相同，直接抄 source 就会把繁体旧字带进菜单。
				// 优先用该窗口预先算好的纸色（与抖动相位无关）；没有时再
				// 就近找本帧新画出来的纸色，绝不把旧底图原像素抄回来。
				// 但选中菜单项的反色高亮条是黑底，黑底像素可能与参考里的
				// 旧字形像素偶然相等；它整行都是非纸色黑底，不是纸面
				// 抖动空洞。用"同一行、同一窗口实测区"的主色判断：纸面行
				// 主色是纸色，高亮条行主色是黑色（边框橙色只是少数，白字
				// 也只是少数）。只有主色是纸色的行才按纸面补色，否则保留
				// source 原色，避免黑底（尤其紧贴上方纸面的高亮条顶行）
				// 被纸色挖出破洞。行统计按 (y, x 范围) 缓存，同一行只算
				// 一次，避免逐像素扫描邻域拖慢建筑内渲染。
				static int ctx_cache_y   = -1;
				static int ctx_cache_x0  = 0;
				static int ctx_cache_x1  = 0;
				static bool ctx_paper_row = false;
				int span_x0              = x;
				int span_x1              = x;
				while (span_x0 - 1 >= bx0 && force_row[span_x0 - 1 - bx0] == 2) {
					--span_x0;
				}
				while (span_x1 + 1 < bx1 && force_row[span_x1 + 1 - bx0] == 2) {
					++span_x1;
				}
				if (ctx_cache_y != y || ctx_cache_x0 != span_x0 ||
				    ctx_cache_x1 != span_x1) {
					uint32_t colors[16] = {};
					int counts[16]      = {};
					int n               = 0;
					const int total     = span_x1 - span_x0 + 1;
					for (int nx = span_x0; nx <= span_x1; ++nx) {
						const uint32_t c = src_row[nx] & 0x00ffffffu;
						int k            = 0;
						for (; k < n; ++k) {
							if (colors[k] == c) {
								++counts[k];
								break;
							}
						}
						if (k == n && n < 16) {
							colors[n] = c;
							counts[n] = 1;
							++n;
						}
					}
					int best     = 0;
					uint32_t dom = 0;
					for (int k = 0; k < n; ++k) {
						if (counts[k] > best) {
							best = counts[k];
							dom  = colors[k];
						}
					}
					ctx_cache_y   = y;
					ctx_cache_x0  = span_x0;
					ctx_cache_x1  = span_x1;
					ctx_paper_row = total > 0 && best * 100 >= total * 40 &&
					                style_paper_like(dom);
				}
				if (ctx_paper_row) {
					uint32_t paper =
					        color_row != nullptr ? color_row[x - bx0] : 0;
					if (paper == 0) {
						for (int distance = 1; distance <= 12 && paper == 0;
						     ++distance) {
							for (int direction = -1; direction <= 1;
							     direction += 2) {
								const int nx = x + direction * distance;
								if (nx < bx0 || nx >= bx1) {
									continue;
								}
								const uint32_t candidate =
								        src_row[nx] & 0x00ffffffu;
								if (candidate ==
								            (ref_row[nx] & 0x00ffffffu) ||
								    !style_paper_like(candidate)) {
									continue;
								}
								paper = candidate;
								break;
							}
						}
					}
					if (paper == 0) {
						continue;
					}
					color = paper;
				}
			}
			// RESTD 诊断（定案后回收）：真正写回低清的像素，在此计数。
			++rest_wrote_total;
			for (int dy = 0; dy < HdScale; ++dy) {
				uint32_t* out = dst_rows[dy] +
				        static_cast<size_t>(x) * HdScale;
				out[0] = color;
				out[1] = color;
				out[2] = color;
				out[3] = color;
			}
		}
	}
	if (keep_mask_count > 0 || keep_mask_hit_total > 0) {
		sea2_trace_event("KEEPMASK n=%zu hit=%u", keep_mask_count,
		                 keep_mask_hit_total);
	}
	if (restore_diag) {
		sea2_trace_event("REST total=%u", rest_total);
		int rest_blocks_printed = 0;
		int rest_blocks_total   = 0;
		for (auto by = 0; by < RestBlockH; ++by) {
			for (auto bx = 0; bx < RestBlockW; ++bx) {
				const auto i = by * RestBlockW + bx;
				if (rest_back[i] == 0) {
					continue;
				}
				++rest_blocks_total;
				if (rest_blocks_printed >= 64) {
					continue;
				}
				++rest_blocks_printed;
				sea2_trace_event("RESTB %d,%d n=%u", bx * 16, by * 16,
				                 static_cast<unsigned>(rest_back[i]));
			}
		}
		if (rest_blocks_total > rest_blocks_printed) {
			sea2_trace_event("REST blocks_truncated=%d/%d",
			                 rest_blocks_printed, rest_blocks_total);
		}
		for (auto i = 0; i < rest_pix_count; ++i) {
			const auto& s = rest_pix[i];
			sea2_trace_event("RESTPIX %d,%d src=%06x ref=%06x", s.x, s.y,
			                 static_cast<unsigned>(s.src),
			                 static_cast<unsigned>(s.ref));
		}
	}
	// RESTD 诊断（定案后回收）：建筑内 dirty 帧在恢复扫描后打一行：恢复
	// 包围盒、登记掩码数、掩码命中、真正写回低清的像素数。解释 KEEPMASK
	// hit=0 异常，并量化第2层写回对退出转场残留的贡献。注意只在扫描
	// 实际执行时才会出现这行；!any / 退化盒会先早退。
	if (building_overlay && frame_writes_seen) {
		sea2_trace_event(
		    "RESTD box=%d,%d-%d,%d n=%zu hit=%u wrote=%u",
		    bx0, by0, bx1, by1, keep_mask_count, keep_mask_hit_total,
		    rest_wrote_total);
	}
}

void SEA2_HD_Composite(const uint32_t* source, const int source_width,
                       const int source_height, uint32_t* destination,
                       const int destination_pitch)
{
	if (!source || !destination || source_width <= 0 || source_height <= 0 ||
	    destination_pitch < source_width * HdScale * 4) {
		return;
	}


	const auto destination_stride = destination_pitch / 4;

	// 第二遍绘制里判定"这一帧不该再画"时，已经画上去的瓦片要等下一帧合成才会
	// 消失。直接置 frame_dirty 没用：函数末尾会把它清成 false，请求等于没提，
	// 于是错误的高清格要拖到鼠标重绘才被纠正。这里单独记一笔，末尾再合并。
	bool frame_rebuild = false;

	// Nearest-neighbour 4x is only the fallback for unsupported pixels. KAO
	// pixels below come directly from their RGBA HQX assets, never from this
	// BGRX frame and never through palette quantisation.
	for (int y = 0; y < source_height; ++y) {
		auto* out = destination + static_cast<size_t>(y) * HdScale * destination_stride;
		const auto* in = source + y * source_width;
		for (int x = 0; x < source_width; ++x) {
			const auto color = in[x];
			out[x * 4 + 0] = color;
			out[x * 4 + 1] = color;
			out[x * 4 + 2] = color;
			out[x * 4 + 3] = color;
		}
		const auto row_bytes = static_cast<size_t>(source_width) * HdScale * 4;
		for (int dy = 1; dy < HdScale; ++dy) {
			std::memcpy(out + dy * destination_stride, out, row_bytes);
		}
	}

	// 淡入/淡出检测与窗口识别都必须在本帧任何 HD 图形绘制之前完成：
	//   - window_update 决定本帧哪些矩形是游戏窗口，draw_frame_picture 直接
	//     用当前帧的窗口状态建遮挡掩码，不再沿用上一帧（少一轮无效判定）；
	//   - 计算器 / 是否选择框的占位矩形也在这里登记，底层遇到占位格可以
	//     整块跳过逐格归属判定。
	// One brightness sample per cell of a coarse grid, compared with the frame a
	// whole window of frames older. A fade repaints the entire screen, while a
	// dialog, a label or the pointer only repaints part of it.
	LumaGrid luma_grid = {};
	for (int cell_y = 0; cell_y < LumaRows; ++cell_y) {
		const auto y = (cell_y * source_height) / LumaRows;
		const auto* line = source + static_cast<size_t>(y) * source_width;
		for (int cell_x = 0; cell_x < LumaCols; ++cell_x) {
			const auto x = (cell_x * source_width) / LumaCols;
			luma_grid[cell_y * LumaCols + cell_x] =
			        static_cast<uint8_t>(channel_sum(line[x]) / 3);
		}
	}
	const bool have_history = luma_history_count == LumaHistorySize;
	int changed_cells       = 0;
	int drift_sum           = 0;
	if (have_history) {
		const auto& oldest_grid = luma_history[luma_history_next];
		for (size_t i = 0; i < luma_grid.size(); ++i) {
			const auto difference = static_cast<int>(luma_grid[i]) -
			                        static_cast<int>(oldest_grid[i]);
			if (difference > 4 || difference < -4) {
				++changed_cells;
			}
			drift_sum += difference;
		}
	}
	luma_history[luma_history_next] = luma_grid;
	luma_history_next = (luma_history_next + 1) % LumaHistorySize;
	if (luma_history_count < LumaHistorySize) {
		++luma_history_count;
	}

	const bool whole_screen_moved = changed_cells * 100 >= LumaCells * 35;
	const bool brightening        = drift_sum > 6 * LumaCells;
	const bool darkening          = drift_sum < -6 * LumaCells;
	screen_fading      = have_history && whole_screen_moved &&
	                (brightening || darkening);

	// 新窗口的识别必须在本帧任何 HD 图形绘制之前完成，这样窗口盖住的地方
	// 同一帧就会被撤掉；窗口的核对也在这一步做。
	if (source_width == VgaWidth && source_height == VgaHeight) {
		window_update(source, source_width, source_height);
		plan_layer_claims(source, source_width);
		detect_dialogs_by_style(source, source_width, source_height);
	}

	// 建筑内景小画（方案 B）：只在画面确实是那张图时替换成 4 倍平滑版本。
	if (source_width == VgaWidth && source_height == VgaHeight) {
		frame_map_keep.fill(0);
		frame_reference_valid.fill(0);
		frame_hd_art.fill(0);
		// 指针掩码不再整屏清零：上一帧登记过的像素逐个还原，成本与箭头
		// 像素数成正比，而不是 640x400。
		for (const auto index : pointer_notes) {
			pointer_overlay_mask[index] = 0;
		}
		pointer_notes.clear();
		frame_used_direct_paste = false;
		// 遮挡判定由本帧绘制重新给出；没给出前按"都遮挡"处理（旧行为）。
		window_occludes_valid = false;
		// 资料框纸面也由本帧底图绘制重算；底图没认出来时不能沿用上一帧。
		profile_dialog_paper_on_screen = false;
		// 逐格纸面掩码同理：本帧可能根本没调用底图绘制（图没被 mask 住），
		// 扫描不会执行，沿用上一帧就会让底图记账被继续否决。只清资料框
		// 那几行，不做整屏填充。
		if (profile_paper_mask.size() !=
		    static_cast<size_t>(VgaWidth) * VgaHeight) {
			profile_paper_mask.assign(
			        static_cast<size_t>(VgaWidth) * VgaHeight, 0);
		} else {
			for (int cy = ProfileDialogTop - ContentYOffset;
			     cy < ProfileDialogBottom - ContentYOffset; ++cy) {
				auto* mrow =
				        profile_paper_mask.data() +
				        static_cast<size_t>(cy + ContentYOffset) * VgaWidth;
				std::fill(mrow + ProfileDialogLeft,
				          mrow + ProfileDialogRight,
				          static_cast<uint8_t>(0));
			}
		}
		draw_scene_pictures(source, source_width, destination,
		                    destination_stride);
	}

	// ---------------------------------------------------------------
	// 港口地图高清（整张地图重建 + 逐格绘制）暂时停用。
	//
	// 这块工作量太大（要按 tile 逐格识别地图、跟踪滚动偏移、测量调色板、
	// 处理遮挡与桥接），收益却有限，因此先停用；代码与素材全部保留，把下面
	// 两行取消注释即可完整恢复。停用期间港口界面上的文字、数字、面板标签、
	// 功能图标（符号路径）与立绘仍然照常高清化。
	// 详见 SEA2HD.md 第 11.1 节（原 docs/notes/koukai2-port-map-hd-shelved.md 已并入该文档）。
	// ---------------------------------------------------------------
	// if (source_width == VgaWidth && source_height == VgaHeight) {
	// 	update_port_map(source, source_width);
	// 	draw_port_map(source, source_width, destination,
	// 	              destination_stride);
	// }

	// The six fixed portrait boxes showing their picture together is what
	// identifies the character selection screen. Only boxes that still hold that
	// picture count: the commands themselves stay in the list for the rest of the
	// session, so counting them would keep the screen "active" long after it is
	// gone and paint portraits over the next one.
	int scene_intact     = 0;
	int scene_locked     = 0;
	int scene_detailed   = 0;
	for (const auto& command : draw_commands) {
		if (!is_scene_portrait_box(command)) {
			continue;
		}
		if (!command.locked) {
			continue;
		}
		++scene_locked;
		const auto* region = kao_box_origin(command, source, source_width);
		std::array<uint8_t, KaoRelationBytes> bits = {};
		build_relation_bits(region, source_width, bits);
		const auto structure = count_relation_structure(bits);
		if (structure < KaoMinRelationStructure) {
			continue;
		}
		const auto change = compare_relation_bits(command.reference, bits);
		if (change.total() <= KaoSceneIntactTolerance) {
			++scene_intact;
		}
		// A portrait is full of edges, so its pattern is dense. Flat water, a
		// harbour, a menu or any other screen leaves the box far flatter, which
		// is what tells the next screen from this one even when its flat areas
		// happen to fall on the same side of a neighbour comparison.
		if (structure * 2 >= count_relation_structure(command.reference)) {
			++scene_detailed;
		}
	}

	// The commands of the selection screen are removed once that screen is gone,
	// instead of being followed for the rest of the session. Two independent
	// signs say it is gone, and both only ever remove commands, so the frame by
	// frame rules above stay exactly as they are.
	//
	// The game paints every screen change from or to black; the selection screen
	// itself fades in from black before it is drawn, so a black frame after it
	// was lit can only be the way out.
	int screen_luma = 0;
	for (const auto cell : luma_grid) {
		screen_luma += cell;
	}
	screen_luma /= LumaCells;
	// The fade out passes through every brightness, so the lit state has to be
	// remembered until the black frame is reached, not recomputed every frame.
	if (screen_luma >= KaoLitScreenLuma) {
		screen_has_been_lit = true;
	}
	// 粗网格只用来提前排除“明显不黑”的画面；真正的判据是整屏逐像素全黑，
	// 这样清理一定发生在淡出结束之后，屏幕上不会有任何东西跟着一起消失。
	const bool screen_black_now =
	        screen_luma <= KaoBlackScreenLuma &&
	        screen_is_fully_black(source, source_width, source_height);
	const bool full_black = screen_black_now && screen_has_been_lit;
	if (scene_switch_cooldown > 0) {
		--scene_switch_cooldown;
	} else if (full_black) {
		scene_switch_cooldown = SceneSwitchCooldown;
		drop_scene_commands();
		// 同一时刻把上一场景的文本记录一起作废：黑屏期间游戏才画新场景，
		// 所以这里丢掉的一定是旧画面的东西。
		drop_scene_text_state();
		screen_has_been_lit  = false;
		frames_since_black  = 0;
		// 新场景从黑屏淡入：第一帧就开始识别，不等完全亮起。
		scene_before_black   = sea2_scene;
		scene_in_building    = false;
		interior_miss_frames = 0;
		building_probe_frames = 0;
		scene_building_reported = false;
		graph_search_signature_valid = false;
		graph_unlocated_cursor = 0;
		for (auto& art : graph_arts) {
			art.matched = false;
		}
		scene_probe_pending  = true;
		scene_probe_candidate = Sea2Scene::Unknown;
		scene_probe_stable   = 0;
		sea2_scene           = Sea2Scene::Unknown;
		ascii_panel_valid        = false;
		panel_scan_pending       = true;
		panel_scan_hash          = 0;
		panel_scan_count         = 0;
	}
	if (frames_since_black < 1000000) {
		++frames_since_black;
	}

	// 场景识别：黑屏后的第一帧就开始判，不等画面完全亮起。整屏图/内景的
	// 匹配本身在淡入中途就能成立（颜色投票算出的就是这一帧的增益），新游戏
	// 靠六框关系位，与亮度无关。非 Other 的结果连续两帧一致才定案；到超时
	// 仍未定案则归入其他，保证一定能收敛。
	if (scene_probe_pending && frames_since_black >= 1) {
		const auto candidate = classify_scene();
		const bool confident = candidate != Sea2Scene::Unknown &&
		                       candidate != Sea2Scene::Other;
		if (confident) {
			if (candidate == scene_probe_candidate) {
				++scene_probe_stable;
			} else {
				scene_probe_candidate = candidate;
				scene_probe_stable    = 1;
			}
		}
		const bool decided = confident && scene_probe_stable >= SceneProbeConfirmFrames;
		if (decided || frames_since_black >= SceneProbeTimeoutFrames) {
			scene_probe_pending = false;
			const auto scene    = decided ? candidate : Sea2Scene::Other;
			if (scene != sea2_scene) {
				const bool in_building =
				        scene == Sea2Scene::Port && scene_in_building;
				sea2_scene = scene;
				scene_building_reported = in_building;
				// 港口定案后继续找 30 帧内景，找不到就稳定为港口。
				if (scene == Sea2Scene::Port && !in_building) {
					building_probe_frames = SceneBuildingEnterFrames;
				}
			}
		}
	}

	// 换场景后先把面板上的数字直接扫出来：整块恢复面板时没有逐字符 blit，
	// 不等游戏的第二次重绘。画面一变就重扫；扫描有次数上限，不会一直跑。
	// 注意不能"扫到几格就停"：左右两条面板常常不是同一帧画出来的，提前收手
	// 会让晚出现的那条一直等游戏的逐字符重绘。
	if (panel_scan_pending && frames_since_black <= 240 &&
	    panel_scan_count < 40 && scene_gate_allows_panel_scan()) {
		const auto panel_hash = hash_panel_region(source, source_width);
		if (panel_hash != panel_scan_hash) {
			panel_scan_hash = panel_hash;
			++panel_scan_count;
			scan_panel_digits(source, source_width);
		}
	}

	// A screen that is entered without a fade is caught by the second sign: the
	// six portraits together are dense with edges, so a stretch of frames in
	// which the frozen boxes are no longer dense is the end of the screen just
	// as well. The delay keeps a dialog that keeps several boxes busy for a while
	// from counting as a different screen.
	if (scene_locked >= KaoSceneMinIntactBoxes) {
		if (scene_detailed < KaoSceneMinDetailedBoxes) {
			if (scene_lost_frames < KaoSceneRetireFrames) {
				++scene_lost_frames;
			}
			if (scene_lost_frames >= KaoSceneRetireFrames) {
				drop_scene_commands();
			}
		} else {
			scene_lost_frames = 0;
		}
	}

	portrait_scene_active = scene_intact >= KaoSceneMinIntactBoxes;

	// The blit order above is what normally hides the pointer. Should the game
	// ever draw the six boxes in a way this misses, the recognised screen is
	// the second, later point at which the same is done.
	if (portrait_scene_active && !scene_cursor_suppressed) {
		scene_cursor_suppressed = true;
		MOUSEDOS_SuppressCursorUntilMove();
	}

	// 窗口恢复只会保护"这一帧真的画上了高清"的立绘，所以每帧先全部清空，
	// 下面真正绘制的再置位。
	for (auto& command : draw_commands) {
		command.painted_last = false;
	}
	for (auto it = draw_commands.begin(); it != draw_commands.end(); ++it) {
		// Each portrait box is followed by exactly one of the two algorithms for
		// its whole life: the six fixed boxes of the character selection screen
		// by the scene rule, every other box by the generic rule. They are
		// dispatched here and never call each other except for the scene rule
		// handing a box back when that screen is gone.
		const bool shown = is_scene_portrait_box(*it)
		                         ? scene_box_shows_portrait(*it, source,
		                                                    source_width, source_height)
		                         : dialog_box_shows_portrait(*it, source,
		                                                     source_width,
		                                                     source_height);
		if (!shown) {
			continue;
		}

		const auto& command = *it;
		const auto* asset = get_kao64_asset(command.entry);
		if (!asset) {
			continue;
		}
		it->painted_last = true;
		if (!is_scene_portrait_box(command) &&
		    command.x == ProfileDialogPortraitX &&
		    command.y == ProfileDialogPortraitY) {
			profile_dialog_paint_frame = composite_count;
		}

		// A screen fade dims the game's own pixels, and the artwork has to follow
		// it, otherwise the portrait stays lit while everything else darkens and
		// then pops out. The gain and offset that fit the stored pixels onto this
		// frame are applied to the artwork as well.
		const bool modulate = screen_fading &&
		                      (command.fade_gain[0] < 0.999f ||
		                       command.fade_gain[1] < 0.999f ||
		                       command.fade_gain[2] < 0.999f);
		const auto fade_channel = [&command](const uint8_t value, const int channel) {
			const auto scaled = static_cast<double>(command.fade_gain[channel]) *
			                            static_cast<double>(value) +
			                    static_cast<double>(command.fade_offset[channel]);
			return static_cast<uint8_t>(std::clamp(scaled, 0.0, 255.0));
		};

		// 立绘上有没有指针：指针是游戏画进帧缓冲的，只能从低清源里贴回去。
		// 立绘的遮挡判定按"邻像素相等关系"的图案做，箭头内部整片的同色
		// （填充）不会改变图案，于是立绘的高清会画进箭头内部，箭头变得
		// 残缺、只剩一圈低清描边。这里在指针方框内直接与锁存时的立绘像素
		// 比颜色：颜色变了的就是箭头本体，保留低清并登记，最终统一贴回。
		const PointerGuard pointer;
		const auto is_pointer_pixel = [&](const int fx, const int fy,
		                                  const int lx, const int ly) {
			if (!command.pixels_valid || !pointer.inside_draw(fx, fy)) {
				return false;
			}
			const auto stored =
			        command.pixels[static_cast<size_t>(ly) * Kao64Width + lx] &
			        0x00ffffffu;
			const auto current =
			        source[static_cast<size_t>(fy) * source_width + fx] &
			        0x00ffffffu;
			return reference_distance(stored, current) >
			       KaoPointerStoredTolerance;
		};

		for (int y = 0; y < Kao64Height * HdScale; ++y) {
			const auto* src = asset->rgba.data() +
			                  static_cast<size_t>(y) * Kao64Width * HdScale * 4;
			// A window, a label or the pointer sits there: leave those blocks
			// alone so the game's own pixels stay on top of the portrait.
			const auto* covered_row =
			        command.covered.data() +
			        static_cast<size_t>(y / HdScale) * Kao64Width;
			auto* dst = destination +
			            (static_cast<size_t>(command.y + ContentYOffset) * HdScale + y) *
			                    destination_stride +
			            static_cast<size_t>(command.x) * HdScale;

			for (int x = 0; x < Kao64Width * HdScale; ++x) {
				if (covered_row[x / HdScale] != 0) {
					continue;
				}
				const int lx = x / HdScale;
				const int ly = y / HdScale;
				const int fx = static_cast<int>(command.x) + lx;
				const int fy = static_cast<int>(command.y) + ContentYOffset + ly;
				if (is_pointer_pixel(fx, fy, lx, ly)) {
					note_pointer_pixel(fx, fy);
					continue;
				}
				const auto alpha = src[x * 4 + 3];
				if (alpha == 0) {
					continue;
				}
				auto b = src[x * 4 + 0];
				auto g = src[x * 4 + 1];
				auto r = src[x * 4 + 2];
				if (modulate) {
					b = fade_channel(b, 0);
					g = fade_channel(g, 1);
					r = fade_channel(r, 2);
				}
				if (alpha == 255) {
					dst[x] = Bgrx8888{b, g, r};
					continue;
				}

				const auto previous = dst[x];
				const auto dr = static_cast<uint8_t>((previous >> 16) & 0xff);
				const auto dg = static_cast<uint8_t>((previous >> 8) & 0xff);
				const auto db = static_cast<uint8_t>(previous & 0xff);
				dst[x] = Bgrx8888{blend_channel(b, dr, alpha),
				                  blend_channel(g, dg, alpha),
				                  blend_channel(r, db, alpha)};
			}
		}
	}

	// 第2层窗口覆盖：所有比窗口低层的 HD（第1层底图、第2层立绘、素材）都已
	// 画完，这里把窗口真正重画过的格子退回游戏原像素，窗口一定压住低层。
	if (source_width == VgaWidth && source_height == VgaHeight) {
		// 整屏框体恢复只在真正的港口界面用：那时整屏就是这个框体。建筑内虽然
		// 也判成 Port（同一套框体 + 内景 + 面板叠在一起），但整屏逐像素退回
		// 会把框体高清图（含已烘焙的标签）擦成低清原字。建筑内只恢复游戏真正
		// 重画过的窗口即可。
		window_restore_pixels(source, source_width, source_height,
		                      destination, destination_stride,
		                      sea2_scene == Sea2Scene::Port &&
		                              !scene_in_building,
		                      sea2_scene == Sea2Scene::Port &&
		                              scene_in_building);
	}

	// 第3层：计算器与 GRAPH 事件插画。必须画在第2层窗口与立绘之后、
	// 是否选择框之前，保证"高层次遮挡低层次"。计算器只在建筑内出现，
	// 事件插画在建筑/航海/战斗等场景都会出现；港口主界面不运行 GRAPH 管线。
	if (source_width == VgaWidth && source_height == VgaHeight &&
	    scene_gate_allows_graph_pictures()) {
		draw_graph_pictures(source, source_width, destination,
		                    destination_stride);
	}

	// Simplified text glyphs are drawn after the portraits so they always win.
	// A cell that no longer looks like a glyph is simply skipped this frame;
	// it is never deleted, so the next redraw brings the text back.
	// ---------------------------------------------------------------
	// 【2026-11-19 取消字形让位】整屏图只负责静态美术；运行时有编码的文字
	// 一律由字形管线重画。原版美术若是烘焙文字，运行时那里根本没有字形
	// blit，也就不会被登记成文字格；反之被登记的文字格必定该交给高清字形。
	// ---------------------------------------------------------------
	if (source_width == VgaWidth && source_height == VgaHeight) {
		// 先核对上一帧留下的整块美术记录：已经被擦掉的当场作废，之后判断
		// 遮挡时只考虑此刻真的还在屏幕上的东西。
		verify_cover_rects(source, source_width, source_height);
		uint16_t pointer_x      = 0;
		uint16_t pointer_y      = 0;
		const bool have_pointer = MOUSEDOS_GetCursorPosition(pointer_x, pointer_y);

		// Text is written in whole lines, so the frame is handled in two passes:
		// first every cell is read on its own, which also records the colours
		// its line is painted with, then the cells the pointer hides borrow
		// both from a cell beside them.
		const auto pointer_reaches = [&](const TextCell& cell) {
			if (!have_pointer) {
				return false;
			}
			const int px = static_cast<int>(pointer_x);
			const int py = static_cast<int>(pointer_y);
			return px >= static_cast<int>(cell.x) - TextPointerMargin &&
			       px < static_cast<int>(cell.x) + TextGlyphWidth +
			                    TextPointerMargin &&
			       py >= static_cast<int>(cell.y) + ContentYOffset -
			                    TextPointerMargin &&
			       py < static_cast<int>(cell.y) + ContentYOffset +
			                    TextGlyphHeight + TextPointerMargin;
		};
		int seen_now    = 0;
		int seen_before = 0;
		int vanished    = 0;
		for (auto& cell : text_cells) {
			const bool was_seen  = cell.seen_last_frame;
			cell.seen_this_frame = false;
			cell.seen_last_frame = false;
			// 网点标记只在这一帧成立时才保留，跨帧跨画面一律作废。
			cell.stipple         = false;
			cell.row_mask        = 0;
			cell.pointer_hidden  = false;
			cell.rect_covered    = false;
			if (was_seen) {
				++seen_before;
			}
			uint16_t record     = 0;
			uint32_t background = 0;
			uint32_t ink        = 0;
			GlyphMask observed  = {};
			// 普通识别成功就够了：行掩码只用来判断这一格有多少像素不属于文字。
			// 掩码为 0 表示整格都被别的东西盖住，此时照样整格画高清再逐像素
			// 还原——看得见的部分是高清，被盖住的像素原样贴回，两者都不吃亏。
			int band_fail        = 0;
			int band_fail_colors = 0;
			bool readable = identify_text_cell(source, source_width, cell.x, cell.y,
			                                  record, background, ink, &observed,
			                                  &band_fail, &band_fail_colors);
			if (readable) {
				cell.row_mask = text_cell_clean_rows(source, source_width, cell.x,
				                                     cell.y, observed, background,
				                                     ink);
			}
			if (!readable) {
				// 网点字（不可用的菜单项）：记录号来自字库 blit，画面里只有
				// 一半笔画。校验通过后直接按 50% 灰画高清字形，不再叠网点。
				if (cell.known) {
					uint32_t stipple_ink = 0;
					uint32_t stipple_bg  = 0;
					int stipple_phase    = 0;
					if (identify_text_cell_stipple(source, source_width,
					                               cell.x, cell.y, cell.mask,
					                               have_pointer,
					                               static_cast<int>(pointer_x),
					                               static_cast<int>(pointer_y),
					                               stipple_ink, stipple_bg,
					                               &stipple_phase)) {
						const uint16_t stipple_rows = text_cell_clean_rows(
						        source, source_width, cell.x, cell.y, cell.mask,
						        stipple_bg, stipple_ink, true, stipple_phase);
						// 一行都对不上说明这不是网点字，别让它挡住后面的
						// 面板遮挡判定。
						if (stipple_rows != 0) {
							cell.background      = stipple_bg;
							cell.ink             = stipple_display_gray(stipple_ink,
							                                            stipple_bg);
							cell.screen_ink      = stipple_ink;
							cell.stipple         = true;
							cell.stipple_phase   = static_cast<uint8_t>(stipple_phase);
							cell.row_mask        = stipple_rows;
							cell.misses          = 0;
							cell.seen_this_frame = true;
							cell.seen_last_frame = true;
							cell.verified        = true;
							cell.trace_path      = 2;
							++seen_now;
							continue;
						}
					}
				}
				// 指针遮挡兜底：指针压在笔画上时精确形状匹配必然失败，改按
				// 记住的字形形状核对（墨色至少占形状 75%，形状外空位至多占
				// 可见像素 35%）。这次形状核对同时就是"这一格仍属于当前画面"
				// 的证明——别的画面上像素不可能这么高比例地吻合这一形状，不会
				// 跨画面重画。认过后照绘制路径整格画高清，指针像素随后逐格
				// 还原，指针永远在上。
				if (cell.known && pointer_reaches(cell)) {
					uint32_t covered_background = 0;
					uint32_t covered_ink        = 0;
					if (identify_text_cell_while_covered(
					            source, source_width, cell.x, cell.y, cell.mask,
					            covered_background, covered_ink)) {
						cell.background      = covered_background;
						cell.ink             = covered_ink;
						cell.screen_ink      = covered_ink;
						cell.misses          = 0;
						cell.row_mask        = 0;
						cell.seen_this_frame = true;
						cell.seen_last_frame = true;
						cell.verified        = true;
						cell.trace_path      = 3;
						++seen_now;
						continue;
					}
				}
				// 对话框、按钮、面板压住一部分笔画：精确匹配会因为压上来的异物
				// 颜色超限而失败。判据是矩形弃权——比这一格更晚画出的登记遮挡
				// 矩形内的像素弃权，其余可见像素必须与记住的字形逐像素吻合，
				// 就说明这一格仍是这个字，并且仍画在当前画面上。认过后照常整格
				// 画高清，被压的像素在绘制末尾原样贴回，露出的笔画保持高清——
				// 不再整格退回游戏原始像素，这正是“对话框盖住文字一角、连续
				// 几个字一起变回繁体”的根因。遮挡物横压行中间列（是/否选择框
				// 就是这种形态）时旧判据一行干净行都数不出来，弃权判据不受
				// 遮挡形态影响。
				if (cell.known) {
					uint32_t part_background = 0;
					uint32_t part_ink        = 0;
					uint16_t part_rows       = 0;
					int rect_abstained       = 0;
					int part_fail            = 0;
					int part_colors          = 0;
					bool part_ok = identify_text_cell_partly_covered(
					        source, source_width, cell.x, cell.y, cell.mask,
					        part_background, part_ink, &part_rows, &part_fail,
					        &part_colors, cell.order, &rect_abstained);
					// 面板纸色与文字底纸色相同时，按颜色分不出遮挡，但没被压住
					// 的行仍与记下的字形和配色逐像素吻合，用这些干净行同样能
					// 确认这一格还在。
					if (!part_ok && cell.background != cell.ink) {
						const uint16_t rows = text_cell_clean_rows(
						        source, source_width, cell.x, cell.y, cell.mask,
						        cell.background, cell.ink);
						int clean = 0;
						for (uint16_t bits = rows; bits != 0;
						        bits &= static_cast<uint16_t>(bits - 1)) {
							++clean;
						}
						if (clean >= 3) {
							part_ok         = true;
							part_rows       = rows;
							part_background = cell.background;
							part_ink        = cell.ink;
						}
					}
					// 资料框开合动画中，带状噪声会碰巧吻合标点的小掩码，让带
					// 记住字形的标点先于汉字画出（第二次打开才复现：第一次打开
					// 残留的 known/mask 此时才让部分遮挡路径可用）。动画不平稳
					// 期间框内不放行部分遮挡，等游戏真正 blit 文字后走精确匹配，
					// 文字与标点同帧出现。稳定开着时不压制，保住原有的部分遮挡
					// 修复（是/否选择框压字）。
					if (part_ok && sea2_in_profile_band(cell.x, cell.y) &&
					    profile_paper_animating()) {
						part_ok = false;
					}
					// 临时取证（查"是/否框压住一半字形"后删除）：被登记遮挡
					// 压着的格、以及像素反例失败的格，逐次记录判定细节。
					if (rect_abstained > 0 || part_fail == 17) {
						sea2_trace_event(
						    "PART x=%d y=%d rec=%u ok=%d fail=%d colors=%d "
						    "abst=%d rows=%u band=%d anim=%d",
						    cell.x, cell.y,
						    static_cast<unsigned>(cell.record),
						    part_ok ? 1 : 0, part_fail, part_colors,
						    rect_abstained, part_rows,
						    sea2_in_profile_band(cell.x, cell.y) ? 1 : 0,
						    profile_paper_animating() ? 1 : 0);
					}
					if (part_fail == 17 && rect_abstained == 0) {
						// 临时取证（查"是/否框弃权不生效"后删除）：
						// 格内出现最多的两种颜色，用来认出压住这一格的异物。
						uint32_t f_colors[4] = {};
						int f_counts[4]      = {};
						int f_used           = 0;
						const auto* fcell    = source +
							static_cast<size_t>(cell.y + ContentYOffset) *
							    source_width + cell.x;
						for (int r = 0; r < TextGlyphHeight; ++r) {
							const auto* frow = fcell +
							                   static_cast<size_t>(r) *
							                       source_width;
							for (int c = 0; c < TextGlyphWidth; ++c) {
								const auto px = frow[c];
								int i          = 0;
								for (; i < f_used; ++i) {
									if (f_colors[i] == px) {
										break;
									}
								}
								if (i == f_used && f_used < 4) {
									f_colors[f_used] = px;
									++f_used;
								}
								if (i < f_used) {
									++f_counts[i];
								}
							}
						}
						int f_i0 = 0;
						int f_i1 = -1;
						for (int i = 1; i < f_used; ++i) {
							if (f_counts[i] > f_counts[f_i0]) {
								f_i1 = f_i0;
								f_i0 = i;
							} else if (f_i1 < 0 ||
							           f_counts[i] > f_counts[f_i1]) {
								f_i1 = i;
							}
						}
						sea2_trace_event(
						    "PARTFOREIGN x=%d y=%d c0=%08x n0=%d c1=%08x n1=%d "
						    "yesno=%d,%d",
						    cell.x, cell.y, f_colors[f_i0], f_counts[f_i0],
						    f_i1 >= 0 ? f_colors[f_i1] : 0u,
						    f_i1 >= 0 ? f_counts[f_i1] : 0, yesno_x,
						    yesno_y);
					}
					if (part_ok) {
						cell.background      = part_background;
						cell.ink             = part_ink;
						cell.screen_ink      = part_ink;
						cell.row_mask        = part_rows;
						cell.rect_covered    = rect_abstained > 0;
						cell.misses          = 0;
						cell.seen_this_frame = true;
						cell.seen_last_frame = true;
						cell.verified        = true;
						cell.trace_path      = 4;
						++seen_now;
						continue;
					}
				}
				// Under the pointer a failure says nothing: the cell itself is
				// hidden. Anywhere else the glyph really is gone, and a few such
				// frames in a row drop the record, so a cell the screen change
				// left behind can never be painted back below the pointer.
				if (pointer_reaches(cell)) {
					// 整格被指针盖死、自身像素一都对不上时，标记为"指针藏住"，
					// 交给绘制阶段用同行邻居是否仍活着来决定画不画。只有当前
					// 画面已验证过的格子才允许这么做。
					if (cell.known && cell.verified) {
						cell.pointer_hidden = true;
					}
					cell.trace_path = 0;
					cell.trace_fail = band_fail;
					continue;
				}
				if (cell.misses < TextCellMissLimit) {
					++cell.misses;
				}
				if (cell.misses >= TextCellMissLimit) {
					cell.verified = false;
				}
				// A cell that was readable a moment ago and is gone now also
				// marks a screen change.
				if (was_seen) {
					++vanished;
				}
				cell.trace_path = 0;
				cell.trace_fail = band_fail;
				continue;
			}
			cell.misses = 0;
			// The glyph that is really on screen is the best reference for
			// the next time the pointer covers it.
			cell.known           = true;
			cell.record          = record;
			cell.mask            = observed;
			cell.background      = background;
			cell.ink             = ink;
			cell.screen_ink      = ink;
			cell.seen_this_frame = true;
			cell.seen_last_frame = true;
			cell.verified        = true;
			cell.trace_path      = 1;
			++seen_now;
		}
		// 临时取证（查完"标点先于文字显示"后与 trace_ 字段一起删除）：
		// 资料框带内文字格的逐帧状态变化与逐帧汇总。
		{
			static int last_total = -1;
			static int last_seen  = -1;
			static int last_miss  = -1;
			int band_total = 0;
			int band_seen  = 0;
			int band_miss  = 0;
			for (auto& cell : text_cells) {
				if (!sea2_in_profile_band(cell.x, cell.y)) {
					continue;
				}
				++band_total;
				if (cell.seen_this_frame) {
					++band_seen;
				} else {
					++band_miss;
				}
				if (cell.trace_path != cell.trace_prev_path ||
				    cell.trace_fail != cell.trace_prev_fail) {
					sea2_trace_event(
					        "BAND %d,%d prev=%d/%d now=%d/%d rec=%u ch=%04x "
					        "order=%u ink=%08x bg=%08x",
					        cell.x, cell.y, cell.trace_prev_path,
					        cell.trace_prev_fail, cell.trace_path,
					        cell.trace_fail, static_cast<unsigned>(cell.record),
					        sea2_trace_record_char(cell.record), cell.order,
					        cell.ink, cell.background);
					cell.trace_prev_path = cell.trace_path;
					cell.trace_prev_fail = cell.trace_fail;
				}
			}
			const bool open = profile_dialog_open();
			if (open || band_total != last_total || band_seen != last_seen ||
			    band_miss != last_miss) {
				sea2_trace_event("BANDSUM total=%d seen=%d fail=%d open=%d",
				                 band_total, band_seen, band_miss,
				                 open ? 1 : 0);
				last_total   = band_total;
				last_seen    = band_seen;
				last_miss    = band_miss;
			}
		}
		// The screen was replaced when most of the text that was readable a frame
		// ago is gone. Everything that cannot be read right now then loses its
		// trust, including the cells the pointer happens to hide: a record from
		// the previous screen is never painted again, which is what stops the
		// settings screen from leaving characters on the main menu.
		if (vanished >= 4 && vanished * 2 >= seen_before) {
			for (auto& cell : text_cells) {
				if (!cell.seen_this_frame) {
					cell.verified = false;
				}
			}
		}
		for (auto& cell : text_cells) {
			// 底图里的文字不再作为"已烘焙文字"特殊识别：它可能只是原图中的
			// 图画，不能据此跳过正常的遮挡核对与文字重画。
			// 只重画当前帧完整识别出来的文字。任何"被窗口/指针盖住后，再
			// 根据残余笔画认旧字并重画"的退路都删除：底层面板的图形文字一旦
			// 被菜单遮住，就绝不能再借这些路径画回菜单上。
			if (!cell.seen_this_frame) {
				// 被指针整格盖死的格子没有像素可核对，画不画在这里定：文字是
				// 逐行整行写出的，只要同行还有邻居这一帧被识别出来，就说明这一
				// 行仍画在当前画面上，这一格照记下的字形与颜色整格画高清，指针
				// 像素随后贴回。找不到活着的邻居就不画，宁可回低清，也不把旧
				// 画面的字带到新画面上。
				if (!cell.pointer_hidden || !cell.verified || !cell.known) {
					continue;
				}
				// 半径要盖住真实字距，又不能被别的界面借去当证据。主菜单这类
				// 界面字距近 80 像素，±32 的小半径等于永远找不到邻居；但放到
				// 整屏宽也不对：文字逐行整行重写，一行被改写时它自己的邻居会
				// 一起消失，此时同一 y 上远距离“活着”的格只可能是别的界面恰好
				// 同高的文字，不是这一行还在屏幕上的证据。码头建筑内开二级菜单
				// 的残影就是这么来的：二级菜单列 x=240 与一级菜单行 y=120/144/
				// 168 同高，dx=256/288 被 400 的半径当成“这一行还活着”的证据，
				// 把已被二级菜单改写的一级菜单旧字重贴了回来，鼠标不动就一直
				// 残留。指针一次至多盖住相邻一两格，真正的同行邻居离被盖的格
				// 不超过两倍字距（字距 ~80 时约 160），取 160。
				constexpr int LineEvidenceRadius = 160;
				bool line_alive = false;
				for (const auto& other : text_cells) {
					const int dx = static_cast<int>(other.x) -
					               static_cast<int>(cell.x);
					if (other.seen_this_frame && other.y == cell.y &&
					        dx != 0 && dx >= -LineEvidenceRadius &&
					        dx <= LineEvidenceRadius) {
						line_alive = true;
						break;
					}
				}
				if (!line_alive) {
					continue;
				}
			}
			const uint16_t record = cell.record;
			const uint32_t background = cell.background;
			const uint32_t ink        = cell.ink;
			const auto display_record = patched_text_record(cell, record);
			// 文字一律整格画成高清，然后把不属于文字的像素（对话框、按钮、
			// 指针）按"这里本该是什么颜色"逐像素原样贴回，面板就压在最上层。
			const bool drawn = draw_text_cell(display_record, cell.x, cell.y,
			                                  background, ink, destination,
			                                  destination_stride,
			                                  static_cast<uint16_t>(0xffffu));
			// The tile covers the whole cell, so the pointer has to be put
			// back on top of it. Only pixels that carry neither the ink nor
			// the background are touched, so a cell the pointer merely passes
			// by stays fully simplified.
			//
			// 同样地，这一格只要有一部分像素不是文字（对话框、按钮压在上面），
			// 就按"这里本该是什么颜色"逐像素还原：文字保持整格高清，面板则
			// 原样盖回最上层。`row_mask` 为满说明整格都是干净的纯文字，不必还原。
			const bool cell_has_overlay =
			        cell.seen_this_frame && cell.row_mask != 0x3fffu;
			const bool pointer_here =
			        have_pointer &&
			        pointer_over_text_cell(cell.x, cell.y, TextPointerMargin);
			if (drawn && (pointer_here || cell_has_overlay)) {
				restore_pointer_pixels(source, source_width, destination,
				                       destination_stride, cell.x, cell.y,
				                       cell.mask, background,
				                       cell.stipple ? cell.screen_ink : ink,
				                       cell.stipple, cell.stipple_phase);
			}
			// 登记遮挡矩形内的像素最后再贴一遍源像素：矩形里的边框花纹可能
			// 恰好是笔画色或底纸色，逃过了上面按"颜色是不是文字像素"的还原。
			if (drawn && cell.rect_covered) {
				restore_covered_pixels(source, source_width, destination,
				                       destination_stride, cell.x, cell.y,
				                       cell.order);
			}
		}
		if (composite_count % 60 == 0) {
		}
		// Numerals are a separate path and a separate cell size, so they are
		// painted last and always win over the Han text around them. A cell
		// whose bitmap is no longer on screen stops being painted, but it is
		// kept: a pointer or a repaint that temporarily covers the digit must
		// not make it disappear for good.
		//
		// The pointer is painted straight into the frame buffer and its tail is
		// a solid sprite, so a cell it sits on is read from the shape that is
		// still visible. When so little is left that the shape cannot name the
		// colours any more, the colours the cell was last read with are used,
		// but only while the visible rest still agrees with them.
		int ascii_seen     = 0;
		int ascii_vanished = 0;
		for (auto& cell : ascii_cells) {
			cell.seen_this_frame = false;
			const bool covered   = have_pointer &&
			                       ascii_cell_under_pointer(
			                               cell, static_cast<int>(pointer_x),
			                               static_cast<int>(pointer_y));
			uint32_t background = 0;
			uint32_t ink        = 0;
			bool has_foreign    = false;
			// 先用通用识别（它已经能容忍被压住的像素），指针压得太多时再退回
			// “按剩余形状认”的老办法。两条都失败才真的放弃这一格。
			bool identified = identify_ascii_cell(
			        source, source_width, cell, static_cast<int>(pointer_x),
			        static_cast<int>(pointer_y), have_pointer, background, ink,
			        has_foreign);
			// “刚刚 blit 过”只会维持几帧，之后必须重新用画面证明。
			if (cell.fresh > 0) {
				--cell.fresh;
			}
			if (!identified && covered) {
				identified = identify_ascii_cell_while_covered(
				        source, source_width, cell,
				        static_cast<int>(pointer_x),
				        static_cast<int>(pointer_y), background, ink);
			}
			// 最后一条退路和文字格一致：对话框/按钮/窗口压住一部分笔画时，
			// 只要还有几整行与字形逐像素吻合，就仍然认得出这个数字；被压住
			// 的像素在绘制时原样贴回，露出的笔画继续高清。
			if (!identified) {
				identified = identify_ascii_cell_partly_covered(
				        source, source_width, cell, background, ink);
				if (identified) {
					has_foreign = true;
				}
			}
			if (identified) {
				cell.misses          = 0;
				cell.background      = background;
				cell.ink             = ink;
				cell.colors_valid    = true;
				cell.seen_this_frame = true;
				// 指针和对话框都是压在上面的东西，还原时必须在整格里逐像素
				// 进行，只还原指针框会把对话框的像素漏掉。
				cell.has_overlay = has_foreign || covered;
				++ascii_seen;
				continue;
			}
			// Under the pointer a failure says nothing: what is missing is
			// hidden, not gone. Anywhere else the bitmap really is gone.
			if (covered) {
				continue;
			}
			cell.colors_valid = false;
			if (cell.drawn) {
				++ascii_vanished;
			}
			if (cell.misses < 255) {
				++cell.misses;
			}
		}
		// 本帧认出来的格子给出的面板配色，供"底色已铺、数字未落笔"的中间态使用。
		{
			uint32_t pair_inks[16] = {};
			uint32_t pair_bgs[16]  = {};
			int pair_counts[16]    = {};
			int pair_used          = 0;
			for (const auto& known : ascii_cells) {
				if (!known.seen_this_frame) {
					continue;
				}
				int i = 0;
				for (; i < pair_used; ++i) {
					if (pair_inks[i] == known.ink &&
					    pair_bgs[i] == known.background) {
						break;
					}
				}
				if (i == pair_used) {
					if (pair_used >= 16) {
						continue;
					}
					pair_inks[pair_used]   = known.ink;
					pair_bgs[pair_used]    = known.background;
					pair_counts[pair_used] = 0;
					++pair_used;
				}
				++pair_counts[i];
			}
			int best = 0;
			for (int i = 1; i < pair_used; ++i) {
				if (pair_counts[i] > pair_counts[best]) {
					best = i;
				}
			}
			if (pair_used > 0 && pair_counts[best] >= 3) {
				ascii_panel_ink = pair_inks[best];
				ascii_panel_bg  = pair_bgs[best];
				ascii_panel_valid = true;
			}
		}
		// 临时取证（查"读档界面数字掉低清"后删除）：这一帧登记了多少数字格、
		// 认出来多少。ASCIISKIP 一条都没有时，用它判断是"没登记"还是"都画了"。
		if (sea2_hd_frame_index % 30 == 0) {
			sea2_trace_event("ASCIICNT cells=%d seen=%d vanished=%d",
			                 static_cast<int>(ascii_cells.size()),
			                 ascii_seen, ascii_vanished);
		}
		// Several readable numbers gone at once means the screen was replaced.
		// Everything that cannot be read right now then loses its trust, the
		// cell the pointer happens to hide included, so a record from the
		// previous screen is never painted again.
		if (ascii_vanished >= 2 && ascii_vanished >= ascii_seen) {
			for (auto& cell : ascii_cells) {
				if (!cell.seen_this_frame) {
					cell.colors_valid = false;
				}
			}
		}
		for (auto& cell : ascii_cells) {
			const bool covered = have_pointer &&
			                     ascii_cell_under_pointer(
			                             cell, static_cast<int>(pointer_x),
			                             static_cast<int>(pointer_y));
			// 这一格被后画的对话框/窗口盖住了哪一块：被盖住的部分保留游戏
			// 自己的像素，露出来的部分照常画高清，所以压在上面的东西永远在
			// 最上层，而露出的笔画不会退回低清。
			std::array<uint8_t, AsciiGlyphHeight> keep = {};
			int reason      = 0;
			int open_ink    = 0;
			int open_paper  = 0;
			int open_total  = 0;
			int stamp_count = 0;
			uint16_t clean_rows = 0xffff;
			int foreign_in_box  = 0;
			int foreign_out_box = 0;
			const bool fully_covered = ascii_cell_cover_mask(
			        source, source_width, cell, have_pointer,
			        static_cast<int>(pointer_x),
			        static_cast<int>(pointer_y), keep, foreign_in_box,
			        foreign_out_box);
			// 指针的描边和实心箭尾整个落在框内，框外的异色像素只可能来自别的
			// 元素。所以"盖住这一格的只有指针"是能判定的，哪怕指针把整格染满：
			// 指针会移动，镂空处露出的真像素还在，这一帧照旧只画露出来的部分。
			// 留 1/4 余量给四向导航光标，它比普通箭头宽，边角可能探出框一点。
			const int foreign_total = foreign_in_box + foreign_out_box;
			const bool pointer_only =
			        have_pointer && foreign_total > 0 &&
			        foreign_out_box * 4 <= foreign_total;
			// 和文字格同一套逐行判据：一行里只要有一个像素不是它该有的颜色，
			// 这一行就整行保持游戏像素。对话框纸色和面板纸色相同时，按颜色
			// 分不出"盖住"和"自己"，但笔画位上出现纸色就是被压住的直接证据，
			// 这一行停画；对话框消失后笔画回来，这一行重新变干净，绘制恢复。
			// 上层窗口（对话框、面板）盖住的像素一律停画：只有"比这一格画得
			// 晚"（order 更大）的窗口才算，所以窗口自己的文字/数字（画在窗口
			// 之后，order 更大）不受影响。窗口被判定消失后这里立刻不再标记，
			// 绘制自然恢复，无需任何额外状态。
			if (window_rect_count > 0) {
				for (int row = 0; row < AsciiGlyphHeight; ++row) {
					const int y_fb = static_cast<int>(cell.y) +
					                 ContentYOffset + row;
					for (int col = 0; col < AsciiGlyphWidth; ++col) {
						if (keep[row] & (0x80u >> col)) {
							continue;
						}
						// 承载这一格的面板就是它的层，不算遮挡；只有跨在格子上、
						// 更晚出现的窗口才把这些像素标成"被盖住"。
						if (ascii_window_occluded(
						            static_cast<int>(cell.x) + col, y_fb,
						            static_cast<int>(cell.x),
						            static_cast<int>(cell.y), cell.order)) {
							keep[row] = static_cast<uint8_t>(
							        keep[row] | (0x80u >> col));
						}
					}
				}
			}
			if (cell.ink != cell.background) {
				clean_rows = ascii_cell_clean_rows(
				        source, source_width, cell, cell.background,
				        cell.ink, have_pointer, static_cast<int>(pointer_x),
				        static_cast<int>(pointer_y));
				if (clean_rows != 0xffff) {
					for (int row = 0; row < AsciiGlyphHeight; ++row) {
						if ((clean_rows & (1u << row)) == 0) {
							keep[row] = 0xff;
						}
					}
				}
			}
			if (fully_covered && !pointer_only) {
				reason = 1;
				ascii_skip_trace(static_cast<int>(cell.x),
				                 static_cast<int>(cell.y),
				                 static_cast<int>(cell.digit), reason,
				                 open_ink, open_paper, covered,
				                 fully_covered);
				if (cell.drawn) {
					cell.drawn    = false;
					frame_rebuild = true;
				}
				continue;
			}
			if (!cell.seen_this_frame) {
				// 游戏这一帧没有重新画这一格，不等于这一格已经不在屏幕上。
				// 静止画面（读档列表、港口面板）画完一遍之后游戏就不再重绘，
				// 原来"没被指针盖住就停画"会让这些数字在零点几秒后全部掉回
				// 4 倍原像素。这里改用逐像素可见性判定：露出的像素仍然主要
				// 是这个数字的墨色/纸色就继续画高清；换屏、换成别的图形或
				// 颜色对不上时才停画。高亮行的墨/纸互换也由它处理。
				if (!cell.colors_valid) {
					reason = 3;
				} else if (!ascii_cell_visible_matches(source, source_width,
				                                       cell,
				                                       static_cast<int>(pointer_x),
				                                       static_cast<int>(pointer_y),
				                                       cell.background,
				                                       cell.ink)) {
					// 指针压在格上时照常画高清：建筑内 DOS 鼠标驱动把 XOR
					// 光标（背景色 ^0x0f）写进帧缓冲，压在数字上的像素会干扰
					// 上面的逐像素判定，把吻合度压到阈值以下，数字就闪退低清；
					// 指针会移动、它自己的像素随后又原样贴回，停画没有意义
					//（与 reason=5 的指针豁免、循环一"指针下失败说明不了什
					// 么"同理）。判定仍照常调用（保留高亮行墨/纸互换副作用）；
					// 只有指针没压着、又对不上，才是真的被换掉了。
					if (!covered) {
						reason = 4;
					}
				}
				if (reason != 0) {
					ascii_skip_trace(static_cast<int>(cell.x),
					                 static_cast<int>(cell.y),
					                 static_cast<int>(cell.digit), reason,
					                 open_ink, open_paper, covered,
					                 fully_covered);
					// The cell may hold other artwork by now, or too little
					// of it is left to tell. It only stops being painted, so
					// it comes back as soon as its own bitmap is on screen
					// again. The buffer keeps last frame's tile, so the frame
					// has to be rebuilt once to take the ghost number off
					// the screen.
					if (cell.drawn) {
						cell.drawn    = false;
						frame_rebuild = true;
					}
					continue;
				}
			}
			// 一整格连一行干净行都没有：这一格已经被上层对话框整个压住。
			// 停画，并把游戏这一帧的像素原样贴回，绝不能把高清笔画留在
			// 对话框纸面上。
			if (clean_rows == 0) {
				reason = 8;
				ascii_skip_trace(static_cast<int>(cell.x),
				                 static_cast<int>(cell.y),
				                 static_cast<int>(cell.digit), reason,
				                 open_ink, open_paper, covered,
				                 fully_covered);
				if (cell.drawn) {
					cell.drawn    = false;
					frame_rebuild = true;
				}
				restore_ascii_covered_pixels(source, source_width, destination,
				                             destination_stride, cell,
				                             keep.data());
				continue;
			}
			// 只画自己露出来的部分：开放区域里必须同时看得见墨色位和纸色位。
			// 整格被对话框压住时墨色可见数会是 0（对话框纸色和面板纸色同色，
			// 只看颜色分不出来），这一格就不画；指针压住时不适用这一条 —— 它
			// 同样会把墨色可见数打到 0，但它会移动，而且它自己的像素随后会被
			// 原样贴回，退回低清只会让数字在指针旁边闪。
			ascii_cell_open_counts(cell, keep.data(), open_ink, open_paper,
			                       open_total);
			if (!pointer_only &&
			    (open_ink < AsciiMinOpenInk || open_paper < AsciiMinOpenPaper)) {
				reason = 5;
				ascii_skip_trace(static_cast<int>(cell.x),
				                 static_cast<int>(cell.y),
				                 static_cast<int>(cell.digit), reason,
				                 open_ink, open_paper, covered,
				                 fully_covered);
				if (cell.drawn) {
					cell.drawn    = false;
					frame_rebuild = true;
				}
				continue;
			}
			cell.drawn = true;
			draw_ascii_digit(
			        cell, cell.background, cell.ink, destination,
			        destination_stride, keep.data());
			restore_ascii_covered_pixels(source, source_width, destination,
			                             destination_stride, cell,
			                             keep.data());
			if (covered || cell.has_overlay) {
				restore_ascii_pointer_pixels(source, source_width, destination,
				                             destination_stride, cell,
				                             static_cast<int>(pointer_x),
				                             static_cast<int>(pointer_y),
				                             cell.background, cell.ink, true,
				                             &stamp_count);
			}
			// 这一格画定之后，矩形内该显示的内容已全部落进合成缓冲：HD 笔画、
			// keep 里的异色像素（箭头、对话框）按 4 倍原样贴回、指针还原。
			// 底图面板那一遍却把指针方框内"与面板参考图不同"的像素一律登记成
			// 箭头候选——数字自身的墨色/纸色同样过不了归属判定，也被登记，
			// 合成末尾 draw_pointer_overlay 再把它们 4 倍盖回 HD 数字上，光标
			// 旁便出现一圈原图碎片。整格画定后撤掉它矩形内的登记（与整块美术
			// 落地时 clear_pointer_notes 的同一套做法）；格外的箭头登记不受
			// 影响，仍由指针层贴回最上层。
			clear_pointer_notes(static_cast<int>(cell.x),
			                    static_cast<int>(cell.y) + ContentYOffset,
			                    AsciiGlyphWidth, AsciiGlyphHeight);
		}
	}
	// 第三层：是/否选择框。它压在所有对话框/窗口/立绘/文字之上，只让最后
	// 的指针层盖住它，因此低层的立绘不可能再穿透到选择框上。
	if (source_width == VgaWidth && source_height == VgaHeight) {
		draw_yesno_picture(source, source_width, source_height, destination,
		                   destination_stride);
	}
	// 指针层，永远最后画、不受任何遮挡判定影响。位置全部来自 INT 33h 驱动
	// 状态，不做逐帧图像识别，分两种场景：
	//   1. 普通场景：驱动确实画了光标，按 16x16 驱动掩码精确登记箭头本体；
	//   2. 直贴场景（航海）：游戏隐藏了 DOS 光标、自己画箭头，改按驱动位置
	//      每帧差分出当前箭头的包围框后整框贴回（样式随位置变化也能跟上）。
	if (source_width == VgaWidth && source_height == VgaHeight) {
		MouseCursorSprite sprite = {};
		const bool driver_visible = MOUSEDOS_GetCursorSprite(sprite);
		const int hx = sprite.xratio > 0 ? sprite.pos_x / sprite.xratio
		                                : sprite.pos_x;
		const int hy = sprite.pos_y;
		if (frame_used_direct_paste && sprite.driver_present) {
			update_game_pointer(source, source_width, hx, hy);
		} else if (driver_visible) {
			for (int row = 0; row < MouseCursorSpriteSize; ++row) {
				const auto bits = sprite.cursor_mask[static_cast<size_t>(row)];
				if (bits == 0) {
					continue;
				}
				for (int col = 0; col < MouseCursorSpriteSize; ++col) {
					const auto bit = static_cast<uint16_t>(0x8000u >> col);
					if ((bits & bit) == 0) {
						continue;
					}
					note_pointer_pixel(sprite.x + col, sprite.y + row);
				}
			}
		}
	}
	// 所有高清层（面板、窗口、文字、数字、立绘……）都画完之后，最后把本轮
	// 登记的指针像素按 4 倍覆盖上去：指针永远是最高层，不受任何遮挡判定影响。
	draw_pointer_overlay(source, source_width, destination,
	                     destination_stride);

	++composite_count;

	// 循环里请求的"再合成一次"要留到函数返回之后才有效：这行如果无条件写 false，
	// 刚置上的请求就被自己清掉，残留的高清瓦片只能等下一次鼠标重绘才被擦掉。
	// 下一帧里那些格子已经不再请求，所以最多只多合成一帧。
	frame_dirty = frame_rebuild;
}

#pragma endregion
