#pragma once

#include <EpdFontFamily.h>

#include <functional>
#include <memory>

#include "CrossPointSettings.h"
#include "components/themes/BaseTheme.h"

class CoverGridHomeUi;

class UITheme {
  // Static instance
  static UITheme instance;

 public:
  enum class TextVerticalAlignment { TOP, CENTER, BOTTOM };

  UITheme();
  static UITheme& getInstance() { return instance; }

  const ThemeMetrics& getMetrics() const;
  // "Does the foreground screen keep its header band?" Supplied by main.cpp, which owns the
  // ActivityManager; a raw function pointer keeps components/ from depending on activities/.
  using TopBarPolicyFn = bool (*)();
  static void setTopBarPolicy(TopBarPolicyFn fn) { topBarPolicy = fn; }
  // True when this screen shows its title without the top bar: the user turned the top bar off
  // outside Home and the foreground screen is not one that keeps it. The header band survives at
  // compactHeaderHeight(), carrying the title alone — no battery, WiFi bars, clock or rule.
  static bool isTopBarHidden();
  // Band height that holds one title line and nothing else.
  static int compactHeaderHeight();
  const BaseTheme& getTheme() const { return currentTheme ? *currentTheme : fallbackTheme; }
  // The drawable content area: full screen minus the board's viewable insets
  // (bezel / rounded-corner clearance from BoardConfig::ACTIVE.viewableInsets,
  // oriented to the current rotation). THE single place activities should get
  // their content bounds from so every screen clears the bezel identically.
  // Zero-inset on rectangular panels, so no visible change there.
  static Rect getContentArea(const GfxRenderer& renderer);
  Rect getScreenSafeArea(const GfxRenderer& renderer, bool hasFrontButtonHints = false,
                         bool hasSideButtonHints = false);
  // The header band inside the area the front button hints leave free, in any orientation:
  // below the hints when they are a top band (inverted), beside them when they are a side column.
  Rect getSafeHeaderRect(const GfxRenderer& renderer);
  static void drawCenteredText(const GfxRenderer& renderer, Rect screen, int fontId, int y, const char* text,
                               bool black = true, EpdFontFamily::Style style = EpdFontFamily::REGULAR);
  // A bold rule-less header title, aligned like the theme's header (headerTitleAlign).
  void drawPlainHeaderTitle(const GfxRenderer& renderer, Rect screen, int fontId, int y, const char* text);
  // Wraps only overflowing text, then aligns the complete line block within bounds.
  static void drawCenteredWrappedText(const GfxRenderer& renderer, Rect bounds, int fontId, const char* text,
                                      int maxLines, bool black = true,
                                      EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                                      TextVerticalAlignment verticalAlignment = TextVerticalAlignment::CENTER);
  static bool supportsCoverGrid();
  static bool hasCoverGridHome();
  static void drawCoverGridHome(CoverGridHomeUi& home);
  void reload();
  void setTheme(CrossPointSettings::UI_THEME type);
  static int getNumberOfItemsPerPage(const GfxRenderer& renderer, bool hasHeader, bool hasTabBar, bool hasButtonHints,
                                     bool hasSubtitle, int extraReservedHeight = 0);
  static std::string getCoverThumbPath(std::string coverBmpPath, int coverHeight);
  // Path of the contain-fit thumbnail (Epub::getThumbFitBmpPath): the whole cover scaled to
  // fit inside width x height, so a tile that size draws it with no crop and no downscale.
  // Substitutes the same [HEIGHT] placeholder the store keeps, with "<w>x<h>".
  static std::string getCoverThumbFitPath(std::string coverBmpPath, int width, int height);
  static UIIcon getFileIcon(const std::string& filename);
  // A reader status bar's height: its text lane (when any slot is set and the Home-key toggle has
  // not hidden it) plus its progress bar.
  static int getStatusBarHeight(ReaderStatusBarPosition position = ReaderStatusBarPosition::Bottom);
  static int getProgressBarHeight(ReaderStatusBarPosition position = ReaderStatusBarPosition::Bottom);
  static int getReaderStatusBarHeight(ReaderStatusBarPosition position = ReaderStatusBarPosition::Bottom);
  // The saved bar with the open book's text size and font applied.
  static ReaderStatusBarConfig readerStatusBar(ReaderStatusBarPosition position);
  // top: the config is the top bar's, so its own Toggle Top Bar state applies.
  static int getStatusBarHeight(const ReaderStatusBarConfig& config, bool top = false);
  // The font a reader bar's text draws in: its Text Size, or the small font when that size is not loaded.
  static int getStatusBarFontId(const ReaderStatusBarConfig& config);
  // How far below the text's top the bar's 12 px icons sit, so they centre on its letters.
  static int getStatusBarIconDrop(const ReaderStatusBarConfig& config);
  static int getProgressBarHeight(const ReaderStatusBarConfig& config);
  // The board's statusBarOffsetY for the current orientation. The drop is tuned
  // for the panel's bottom edge; an edge with a smaller inset gets less, so the
  // status line keeps the same distance from the screen edge.
  static int getStatusBarOffsetY(const GfxRenderer& renderer);
  // EEGO A4: px the bottom status text rises so it clears the bezel progress bar under it.
  static int getBottomBarTextLift(const GfxRenderer& renderer);

 private:
  BaseTheme fallbackTheme;
  const ThemeMetrics* currentMetrics = &BaseMetrics::values;
  std::unique_ptr<BaseTheme> currentTheme;
  mutable ThemeMetrics adjustedMetrics;
  mutable bool metricsValid = false;
  mutable bool metricsForTouch = false;
  mutable int metricsCompactHeader = 0;
  mutable int metricsMargin = -1;
  static TopBarPolicyFn topBarPolicy;
};

// Helper macro to access current theme
#define GUI UITheme::getInstance().getTheme()
