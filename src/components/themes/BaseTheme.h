#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "fontIds.h"
#include "util/ReaderStatusBarConfig.h"

class Bitmap;
class GfxRenderer;
struct RecentBook;
namespace freeink {
namespace ui {
struct HeaderProps;
struct Rect;
struct BitmapRef;
struct ListItem;
}  // namespace ui
}  // namespace freeink

struct Rect {
  int x;
  int y;
  int width;
  int height;

  explicit Rect(int x = 0, int y = 0, int width = 0, int height = 0) : x(x), y(y), width(width), height(height) {}
};

struct TabInfo {
  const char* label;
  bool selected;
};

// What a reader status bar shows on one paint; its layout comes from the bar's config.
struct ReaderStatusBarContent {
  float bookProgress = 0;
  int currentPage = 0;  // 1-based page within the chapter
  int pageCount = 0;
  bool pageCountEstimated = false;  // the chapter is still building: the total is an estimate
  const char* bookTitle = nullptr;
  const char* chapterTitle = nullptr;
  const char* printedPage = nullptr;    // the printed book's page label, when the book has a page list
  const char* pagePrefix = nullptr;     // leads the page count ("3/5 · 12/180": a manga panel, then its page)
  const char* autoTurnLabel = nullptr;  // bottom bar: replaces the centre item while auto-turn runs
  int8_t swipeHint = -1;            // bottom bar: an arrow replacing the centre item (0 up, 1 right, 2 down, 3 left)
  const char* backLabel = nullptr;  // bottom bar: leads the left cluster after a followed link
  bool bookmarked = false;
  bool returnMark = false;
  bool quoted = false;
  uint8_t translatedMark = 0;
  int edgePadding = 0;     // moves the bar this far in from its screen edge (the preview's button hints)
  int textYOffset = 0;     // lifts the auto-turn label into an empty text lane
  bool fillMargin = true;  // the reader: bars reach into the board's bezel insets
  int insetLeft = 0;
  int insetRight = 0;
  const ReaderStatusBarConfig* config = nullptr;  // defaults to the saved bar
};

struct ThemeMetrics {
  int batteryWidth;
  int batteryHeight;

  int topPadding;
  int batteryBarHeight;
  int headerHeight;
  int verticalSpacing;

  int contentSidePadding;
  int listRowHeight;
  int listWithSubtitleRowHeight;
  // FreeInkUI list shape, consumed by uiThemeTokens() for screens rendered
  // through FreeInkApp: the theme supplies geometry and selection style, the
  // uiScale fonts supply the sizes. Plain data by design — the eventual
  // SD-card theme files will provide exactly these values.
  int listRowGap;     // vertical gap between rows
  int listRowRadius;  // row corner radius (RoundedRaff cards, Lyra pill)
  // Horizontal inset of the whole list band. Non-zero also declares that the
  // theme HAS a band, which is what makes the inset follow the reader's Screen
  // Margin at runtime -- so read UITheme::getMetrics().listInset, never a
  // theme's own constant. 0 = no band: the row's whole indent is
  // listSidePadding (text padding inside the row), which does not follow.
  int listInset;
  int listSidePadding;     // text inset within a row
  int listSelectionStyle;  // 0=invert fill, 1=light pill, 2=underline, 3=triangle (fui::SelectionStyle order)
  int listScrollWidth;     // scroll indicator thickness
  int listScrollSide;      // 0 = right edge, 1 = left edge
  bool listTitleBold;      // bold row titles (RoundedRaff)
  // FreeInkUI header shape, same contract as the list fields above.
  int headerSidePadding;    // title text inset
  int headerUnderlineSize;  // bottom rule thickness (Lyra), 0 = none
  int headerTitleAlign;     // 0 = left, 1 = center, 2 = right (fui::TextAlign order)
  int headerBatterySide;    // 0 = right edge, 1 = left edge
  // Battery in its own corner strip (batteryBarHeight tall) with the title on
  // the lower sub-band spanning the full width (Lyra), vs sharing the title
  // line with a width reserve (Classic, RoundedRaff).
  bool headerBatteryDetached;
  // Header clock opt-out for themes whose title layout can't spare the left
  // reserve (RoundedRaff); the user setting still governs the themes that can.
  bool headerShowsClock = true;
  int menuRowHeight;
  int menuSpacing;

  int tabSpacing;
  int tabBarHeight;
  int coverGridTabBarHeight = 72;
  // Selected-tab pill fills its equal-width slot (legacy RoundedRaff tabs)
  // instead of shrinking to hug the label (legacy Lyra tabs).
  bool tabPillFullSlot = false;

  int scrollBarWidth;
  int scrollBarRightOffset;

  int homeTopPadding;
  int homeCoverHeight;
  int homeCoverTileHeight;
  int homeRecentBooksCount;
  bool homeContinueReadingInMenu;
  int homeMenuTopOffset;

  int buttonHintsHeight;
  int sideButtonHintsWidth;

  int progressBarHeight;
  int progressBarMarginTop;
  int statusBarHorizontalMargin;
  int statusBarVerticalMargin;
  int keyboardKeyHeight;
  int keyboardKeySpacing;
  bool keyboardCenteredText;
  int keyboardVerticalOffset;
  int keyboardTextFieldWidthPercent;
  int keyboardWidthPercent;

  float popupTopOffsetRatio;
  int popupMarginX;
  int popupMarginY;
  int popupFrameThickness;
  int popupCornerRadius;
  bool popupTextBold;
  bool popupTextInverted;
  int popupTextBaselineOffsetY;
  int popupProgressBarHeight;
  bool popupProgressDrawOutline;
  bool popupProgressClampPercent;
  bool popupProgressFillInverted;
  bool popupProgressOutlineInverted;

  int optionPopupItemSpacing;
  int optionPopupInnerPadding;
  int optionPopupSelectionHPadding;
  int optionPopupSelectionVPadding;
  int optionPopupTitleGap;
  bool optionPopupUseSmallFont;
  bool optionPopupOptionFontBold;
  int optionPopupSelectionRadius;
  bool optionPopupSelectionLight;
  bool optionPopupDrawAllRows;
  int optionPopupDialogSideMargin;
  bool optionPopupTitleSeparator;

  int textFieldHorizontalPadding;
  int textFieldNormalThickness;
  int textFieldCursorThickness;
  int textFieldLineEndOffset;

  // Font-selection live preview pane (#2349): inner padding and the share of the
  // content area the pane occupies. previewHeightPercent == 0 disables the pane.
  int previewPadding;
  int previewHeightPercent;
  // FreeInkUI control shape (the control center panel), same contract as the
  // list fields above: quick-setting tiles and slider step buttons, the
  // sheet's free-edge corners, and the capsule slider's corners (255 = full
  // stadium, i.e. radius = half the control height).
  int controlRadius;
  int sheetRadius;
  int capsuleRadius;
};

enum UIIcon {
  None = 0,
  Folder,
  Text,
  Image,
  Book,
  File,
  Recent,
  Settings,
  Transfer,
  Library,
  Plugins,
  Wifi,
  Hotspot,
  BookmarkRibbon,  // renamed from Bookmark to avoid colliding with struct Bookmark (BookmarkStore.h)
                   // when this unscoped enum is pulled into a TU alongside it (e.g. via OptionPopup.h).
                   // Not "BookmarkIcon" — that name is the icon bitmap array in icons/bookmark.h.
  BookmarkReturn,  // hollow bookmark for the session "return here" mark
  Chart,
  Highlight,  // quotation-marks glyph for saved quotes (vs the bookmark ribbon)
  Usb
};

// Default theme implementation (Classic Theme)
// Additional themes can inherit from this and override methods as needed

namespace BaseMetrics {
constexpr ThemeMetrics values = {.batteryWidth = 15,
                                 .batteryHeight = 12,
                                 .topPadding = 5,
                                 .batteryBarHeight = 20,
                                 .headerHeight = 45,
                                 .verticalSpacing = 10,
                                 .contentSidePadding = 20,
                                 .listRowHeight = 30,
                                 .listWithSubtitleRowHeight = 50,
                                 .listRowGap = 0,
                                 .listRowRadius = 0,
                                 .listInset = 0,
                                 .listSidePadding = 20,
                                 .listSelectionStyle = 0,  // invert fill
                                 .listScrollWidth = 4,
                                 .listScrollSide = 0,
                                 .listTitleBold = false,
                                 .headerSidePadding = 18,
                                 .headerUnderlineSize = 0,
                                 .headerTitleAlign = 1,  // centered
                                 .headerBatterySide = 0,
                                 .headerBatteryDetached = false,
                                 .menuRowHeight = 45,
                                 .menuSpacing = 8,
                                 .tabSpacing = 10,
                                 .tabBarHeight = 50,
                                 .scrollBarWidth = 4,
                                 .scrollBarRightOffset = 5,
                                 .homeTopPadding = 40,
                                 .homeCoverHeight = 400,
                                 .homeCoverTileHeight = 400,
                                 .homeRecentBooksCount = 1,
                                 .homeContinueReadingInMenu = false,
                                 .homeMenuTopOffset = 10,
                                 .buttonHintsHeight = 40,
                                 .sideButtonHintsWidth = 30,
                                 .progressBarHeight = 16,
                                 .progressBarMarginTop = 1,
                                 .statusBarHorizontalMargin = 5,
                                 .statusBarVerticalMargin = 19,
                                 .keyboardKeyHeight = 48,
                                 .keyboardKeySpacing = 0,
                                 .keyboardCenteredText = false,
                                 .keyboardVerticalOffset = -13,
                                 .keyboardTextFieldWidthPercent = 85,
                                 .keyboardWidthPercent = 94,
                                 .popupTopOffsetRatio = 0.075f,
                                 .popupMarginX = 15,
                                 .popupMarginY = 15,
                                 .popupFrameThickness = 2,
                                 .popupCornerRadius = 0,
                                 .popupTextBold = true,
                                 .popupTextInverted = true,
                                 .popupTextBaselineOffsetY = -2,
                                 .popupProgressBarHeight = 4,
                                 .popupProgressDrawOutline = false,
                                 .popupProgressClampPercent = false,
                                 .popupProgressFillInverted = true,
                                 .popupProgressOutlineInverted = true,
                                 .optionPopupItemSpacing = 6,
                                 .optionPopupInnerPadding = 16,
                                 .optionPopupSelectionHPadding = 8,
                                 .optionPopupSelectionVPadding = 4,
                                 .optionPopupTitleGap = 10,
                                 .optionPopupUseSmallFont = true,
                                 .optionPopupOptionFontBold = true,
                                 .optionPopupSelectionRadius = 0,
                                 .optionPopupSelectionLight = false,
                                 .optionPopupDrawAllRows = false,
                                 .optionPopupDialogSideMargin = 20,
                                 .optionPopupTitleSeparator = true,
                                 .textFieldHorizontalPadding = 6,
                                 .textFieldNormalThickness = 1,
                                 .textFieldCursorThickness = 3,
                                 .textFieldLineEndOffset = 0,
                                 .previewPadding = 12,
                                 .previewHeightPercent = 30,
                                 .controlRadius = 0,
                                 .sheetRadius = 0,
                                 .capsuleRadius = 0};
}

class BaseTheme {
 public:
  virtual ~BaseTheme() = default;

  // Component drawing methods
  static freeink::ui::BitmapRef checkboxIcon(bool checked);
  static void setCheckboxRow(freeink::ui::ListItem& item, bool checked);
  static void drawCoverPlaceholder(const GfxRenderer& renderer, Rect rect);
  // Draws a pre-dithered cover thumb 1:1, centered and clipped to fill the
  // slot. Rescaling a dithered bitmap aliases badly, so overflow is cropped.
  // thumbPath, when given, notes the draw for the gray cover pass (GrayCovers).
  static bool drawCoverThumbFill(const GfxRenderer& renderer, const Bitmap& bitmap, Rect slot,
                                 const std::string& thumbPath = std::string());
  static void drawProgressBar(const GfxRenderer& renderer, Rect rect, size_t current, size_t total);
  // The shared progress bar, filled to percent (clamped 0..100). Rounded themes
  // (controlRadius > 0) draw a pill: bars 12 px or taller get a rounded outline around an
  // inset track, thinner ones are the track alone. shadedTrack paints the empty part light
  // grey; pass false on screens held for minutes, where the dither can ghost. Square
  // themes draw an outline with a solid fill.
  // whiteFill: the progress fills white, for a bar on a black popup.
  static void drawProgressTrack(const GfxRenderer& renderer, Rect rect, int percent, bool shadedTrack = true,
                                bool whiteFill = false);
  // A chart bar standing on a baseline: top corners rounded on rounded themes.
  static void fillChartBar(const GfxRenderer& renderer, int x, int y, int width, int height);
  // Left aligned (reader mode). iconDrop: the icon's offset below the text top.
  void drawBatteryLeft(const GfxRenderer& renderer, Rect rect, bool showPercentage = true, int fontId = SMALL_FONT_ID,
                       int iconDrop = 6) const;
  virtual void fillBatteryIcon(const GfxRenderer& renderer, Rect rect, uint16_t percentage) const;
  virtual void drawButtonHints(GfxRenderer& renderer, const char* btn1, const char* btn2, const char* btn3,
                               const char* btn4) const;
  // Centres a hint label inside its box, wrapping to two lines rather than overflowing
  // when it is too wide to fit. Shared by the themes that lay hints out as centred
  // boxes (BaseTheme, Lyra); RoundedRaff aligns its labels to the edges of two grouped
  // pills instead, so it deliberately does not use this.
  static void drawHintLabel(GfxRenderer& renderer, int fontId, const char* label, int x, int boxWidth, int boxTop,
                            int boxHeight);
  // X-center (portrait coords) of button-hint slot `slot` (0=btn1 .. 3=btn4) for a
  // hint group labelled `label`. Mirrors drawButtonHints geometry so callers can
  // place a decoration (e.g. a count badge) above a specific hint. Forces Portrait
  // and restores, exactly like drawButtonHints.
  virtual int getButtonHintSlotCenterX(GfxRenderer& renderer, int slot, const char* label) const;
  virtual void drawSideButtonHints(const GfxRenderer& renderer, const char* topBtn, const char* bottomBtn) const;
  // Menu row height as DRAWN by drawButtonMenu. HomeActivity builds its touch
  // grid from this, so hit bands always match the visuals (RoundedRaff derives
  // its row height from the font, not the metrics table).
  virtual int getMenuRowHeight(const GfxRenderer& renderer) const;
  virtual int getListRowStep(bool hasSubtitle) const;
  virtual int getListPageItems(int contentHeight, bool hasSubtitle) const;
  virtual void drawList(const GfxRenderer& renderer, Rect rect, int itemCount, int selectedIndex,
                        const std::function<std::string(int index)>& rowTitle,
                        const std::function<std::string(int index)>& rowSubtitle = nullptr,
                        const std::function<UIIcon(int index)>& rowIcon = nullptr,
                        const std::function<std::string(int index)>& rowValue = nullptr, bool highlightValue = false,
                        const std::function<bool(int index)>& rowDimmed = nullptr, bool valueSmallFont = false,
                        const std::function<bool(int index)>& rowSubtitleLarge = nullptr) const;
  // Hit-test counterpart of drawList: the item index at (x, y), or false when the
  // point falls outside the list body or past the last row of the visible page.
  // Callers MUST pass the same rect, itemCount, selectedIndex and hasSubtitle they
  // gave the draw call — the visible page is derived from selectedIndex exactly as
  // drawList derives it, so the hit bands cannot drift from the visuals. Themes that
  // step rows differently (RoundedRaff's inter-row gap) override this.
  // `rowRect`, when given, receives the on-screen rect of the row that was hit — the
  // geometry is already computed here, so a caller wanting to draw on that row (touch
  // feedback) never has to re-derive it and cannot drift from the hit bands.
  virtual bool listIndexFromPoint(const GfxRenderer& renderer, Rect rect, int itemCount, int selectedIndex,
                                  bool hasSubtitle, int x, int y, int& index, Rect* rowRect = nullptr) const;
  // On touch boards a tappable back button leads the band (see HeaderBackTapTarget); root
  // screens that own the bottom of the stack pass backButton = false.
  virtual void drawHeader(const GfxRenderer& renderer, Rect rect, const char* title, const char* subtitle = nullptr,
                          bool backButton = true) const;
  // Edge inset drawHeader uses for the clock/battery status line (detached
  // layouts hug the corner with a legacy 12px inset instead of the padding).
  static int headerStatusInset();
  // The header band every screen draws in: the caller's full-width rect inset by the
  // board's side insets, its top edge lowered by the board's headerOffsetY (bottom edge
  // fixed). Sets props.bleed so the fill and rule still span `rect`.
  static freeink::ui::Rect headerBand(const GfxRenderer& renderer, freeink::ui::Rect rect,
                                      freeink::ui::HeaderProps& props);
  // Extra header side padding that keeps the title and status clear of rounded corners.
  static int headerCornerClearance(const GfxRenderer& renderer);
  // Radius of the panel's rounded corner at a screen corner in the current orientation: a
  // corner on the panel's physical bottom edge uses bottomCornerRadius when the board sets one.
  static int screenCornerRadius(const GfxRenderer& renderer, bool top, bool left);
  // How far, from the screen's left and right edges, the rounded corners cut into the rows
  // [y, y + height). Chrome in those rows starts at least this far in.
  struct CornerClearance {
    int left;
    int right;
  };
  static CornerClearance cornerClearance(const GfxRenderer& renderer, int y, int height);
  // Columns a corner of radius r cuts from the row d px in from the viewable edge it shares.
  static int cornerIntrusion(int r, int d);
  virtual void drawSubHeader(const GfxRenderer& renderer, Rect rect, const char* label,
                             const char* rightLabel = nullptr) const;
  virtual void drawTabBar(const GfxRenderer& renderer, Rect rect, const std::vector<TabInfo>& tabs,
                          bool selected) const;
  virtual bool tabIndexFromPoint(const GfxRenderer& renderer, Rect rect, const std::vector<TabInfo>& tabs, int x, int y,
                                 int& index) const;
  virtual void drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                   const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                   bool& bufferRestored, std::function<bool()> storeCoverBuffer, int progress) const;
  virtual void drawButtonMenu(GfxRenderer& renderer, Rect rect, int buttonCount, int selectedIndex,
                              const std::function<std::string(int index)>& buttonLabel,
                              const std::function<UIIcon(int index)>& rowIcon) const;
  // Hit-test counterparts of the two draw calls above: the recent-book tile /
  // menu entry at (x, y), or false when the point hits neither. Callers MUST
  // pass the same rect they gave the matching draw call, so the hit bands
  // cannot drift from the visuals. `index` is local to the band (cover 0..n-1,
  // menu 0..buttonCount-1), not a HomeActivity selector index.
  //
  // The base implementations model a horizontal cover strip and a vertical
  // menu stack, which is what every theme but Vega draws. Vega overrides both:
  // its menu is a horizontal row anchored to the screen bottom, and its covers
  // are one hero card above a 3-tile row. getMenuRowHeight() alone cannot
  // express that — it abstracts row height, not row axis or anchor.
  virtual bool recentBookIndexFromPoint(const GfxRenderer& renderer, Rect rect, int recentCount, int x, int y,
                                        int& index) const;
  virtual bool menuIndexFromPoint(const GfxRenderer& renderer, Rect rect, int buttonCount, int x, int y,
                                  int& index) const;
  virtual Rect drawPopup(const GfxRenderer& renderer, const char* message) const;
  virtual void drawOptionPopup(const GfxRenderer& renderer, const char* title, const std::vector<std::string>& options,
                               int selectedIndex) const;
  virtual void fillPopupProgress(const GfxRenderer& renderer, const Rect& layout, const int progress) const;
  // One reader status bar, its slots laid out per its ReaderStatusBarConfig.
  void drawReaderStatusBar(GfxRenderer& renderer, ReaderStatusBarPosition position,
                           const ReaderStatusBarContent& content) const;
  void drawHelpText(const GfxRenderer& renderer, Rect rect, const char* label) const;
  virtual void drawTextField(const GfxRenderer& renderer, Rect rect, const int textWidth, bool cursorMode = false,
                             int contentStartX = 0, int contentWidth = 0) const;
  virtual bool showsFileIcons() const { return false; }
  // Thumb generation height for home covers; 0 means use metrics.homeCoverHeight.
  // Themes with slots wider than 0.6 aspect override this so covers still fill.
  virtual int homeCoverThumbHeight(const GfxRenderer&) const { return 0; }

  // Per-recent-slot thumbnail request. width == 0 is the default shape every theme has used:
  // a cover-fit thumb keyed by height alone, which fills its box and overflows it on one axis
  // (so the tile crops). width > 0 asks for a contain-fit thumb of exactly that box, holding
  // the WHOLE cover, which the tile then draws uncropped and unscaled -- the only way to show
  // a full cover without a downscale, and a downscale darkens a 1-bit dithered bitmap.
  struct CoverThumbSpec {
    int width = 0;
    int height = 0;
  };
  virtual CoverThumbSpec homeCoverThumbSpec(const GfxRenderer&, int slotIndex, const int defaultHeight) const {
    (void)slotIndex;
    return {0, defaultHeight};
  }

  // Shared constants and helpers for battery drawing (used by all themes)
  static constexpr int batteryPercentSpacing = 4;
  static constexpr int wifiBatterySpacing = 6;  // gap between WiFi bars and the battery group
  static void drawBatteryOutline(const GfxRenderer& renderer, int x, int y, int battWidth, int rectHeight);
  static void drawBatteryLightningBolt(const GfxRenderer& renderer, int boltX, int boltY);
  // Rising signal bars drawn so their right edge sits at rightX and their baseline at
  // bottomY. No-op unless the device is associated to a WiFi AP (STA WL_CONNECTED), so
  // it appears only on the network screens where WiFi is actually up.
  static void drawWifiBars(const GfxRenderer& renderer, int rightX, int bottomY);
  static constexpr int kWifiBarsWidth = 4 * 2 + 3 * 1;  // drawWifiBars' footprint
  // A header slot's clock/date text; false for a non-text slot or while the time is unknown.
  static bool headerSlotText(ReaderStatusBarItem item, char* buf, size_t len);

 protected:
  // Draw the header's centre slot (clock and/or date) centred at vertical position y, when it
  // holds one and the time is known. For themes that paint their own Home header.
  void drawTopBarClockDate(const GfxRenderer& renderer, int y) const;
  // Title (and optional right label) alone, in the theme's title font, weight and alignment —
  // no battery, WiFi bars, clock or underline. What drawHeader() paints when the user has turned
  // the top bar off outside Home; the band is metrics.headerHeight tall either way.
  void drawCompactHeader(const GfxRenderer& renderer, Rect rect, const char* title, const char* subtitle) const;
};
