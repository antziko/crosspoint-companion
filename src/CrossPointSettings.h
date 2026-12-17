#pragma once

#include <ArduinoJson.h>
#include <BoardConfig.h>
#include <Epub/ReaderRenderSpec.h>
#include <HalStorage.h>
#include <PersistableStore.h>

#include <cstdint>
#include <iosfwd>
#include <iterator>

#include "util/HomeButtonInput.h"
#include "util/ReaderStatusBarConfig.h"

class CrossPointSettings : public PersistableStore<CrossPointSettings> {
 private:
  // Private constructor for singleton (PersistableStore provides getInstance()).
  CrossPointSettings() = default;

  friend class PersistableStore<CrossPointSettings>;

 public:
  enum SLEEP_SCREEN_MODE {
    DARK = 0,
    LIGHT = 1,
    CUSTOM = 2,
    COVER = 3,
    COVER_CUSTOM = 4,
    BLANK = 5,
    QUICK_RESUME = 6,
    SLEEP_SCREEN_MODE_COUNT
  };
  // CROP is labelled Fill: the image covers the whole screen at its own proportions, edges trimmed.
  enum SLEEP_SCREEN_COVER_MODE { FIT = 0, CROP = 1, SLEEP_SCREEN_COVER_MODE_COUNT };
  // Labelled "Wallpaper Image": Gray, B&W Dots, Inverted Dots, Same as Book Images. Boards
  // without gray (X3) offer only the two dot options; loadFromFile maps the others to dots.
  enum SLEEP_SCREEN_COVER_FILTER {
    NO_FILTER = 0,
    BLACK_AND_WHITE = 1,
    INVERTED_BLACK_AND_WHITE = 2,
    SAME_AS_IMAGES = 3,  // Gray, or dots when Images is B&W Dots
    SLEEP_SCREEN_COVER_FILTER_COUNT
  };

  // Status bar enum - legacy
  enum STATUS_BAR_MODE {
    NONE = 0,
    NO_PROGRESS = 1,
    FULL = 2,
    BOOK_PROGRESS_BAR = 3,
    ONLY_BOOK_PROGRESS_BAR = 4,
    CHAPTER_PROGRESS_BAR = 5,
    STATUS_BAR_MODE_COUNT
  };
  enum STATUS_BAR_PROGRESS_BAR {
    BOOK_PROGRESS = 0,
    CHAPTER_PROGRESS = 1,
    HIDE_PROGRESS = 2,
    STATUS_BAR_PROGRESS_BAR_COUNT
  };
  enum STATUS_BAR_PROGRESS_BAR_THICKNESS {
    PROGRESS_BAR_THIN = 0,
    PROGRESS_BAR_NORMAL = 1,
    PROGRESS_BAR_THICK = 2,
    STATUS_BAR_PROGRESS_BAR_THICKNESS_COUNT
  };
  enum STATUS_BAR_TITLE { BOOK_TITLE = 0, CHAPTER_TITLE = 1, HIDE_TITLE = 2, STATUS_BAR_TITLE_COUNT };
  enum XTC_STATUS_BAR_MODE {
    XTC_STATUS_BAR_HIDE = 0,
    XTC_STATUS_BAR_BOTTOM = 1,
    XTC_STATUS_BAR_TOP = 2,
    XTC_STATUS_BAR_MODE_COUNT
  };

  enum STATUS_BAR_CLOCK_MODE {
    STATUS_BAR_CLOCK_HIDE = 0,
    STATUS_BAR_CLOCK_RIGHT = 1,
    STATUS_BAR_CLOCK_LEFT = 2,
    STATUS_BAR_CLOCK_MODE_COUNT
  };

  // Auto follows the timezone's baked DST rule; On/Off override it — the
  // escape hatch for a zone whose law changed before the firmware caught up.
  enum CLOCK_DST_MODE { CLOCK_DST_AUTO = 0, CLOCK_DST_ON = 1, CLOCK_DST_OFF = 2, CLOCK_DST_MODE_COUNT };

  enum ORIENTATION {
    PORTRAIT = 0,       // 480x800 logical coordinates (current default)
    LANDSCAPE_CW = 1,   // 800x480 logical coordinates, rotated 180° (swap top/bottom)
    INVERTED = 2,       // 480x800 logical coordinates, inverted
    LANDSCAPE_CCW = 3,  // 800x480 logical coordinates, native panel orientation
    ORIENTATION_COUNT
  };

  // Front button layout options (legacy)
  // Default: Back, Confirm, Left, Right
  // Swapped: Left, Right, Back, Confirm
  enum FRONT_BUTTON_LAYOUT {
    BACK_CONFIRM_LEFT_RIGHT = 0,
    LEFT_RIGHT_BACK_CONFIRM = 1,
    LEFT_BACK_CONFIRM_RIGHT = 2,
    BACK_CONFIRM_RIGHT_LEFT = 3,
    FRONT_BUTTON_LAYOUT_COUNT
  };

  // Front button hardware identifiers (for remapping)
  enum FRONT_BUTTON_HARDWARE {
    FRONT_HW_BACK = 0,
    FRONT_HW_CONFIRM = 1,
    FRONT_HW_LEFT = 2,
    FRONT_HW_RIGHT = 3,
    FRONT_BUTTON_HARDWARE_COUNT
  };

  // Side button layout options
  // Default: Up = Previous, Down = Next
  // NEXT_NEXT / PREV_PREV point BOTH side buttons at one direction, for reading
  // one-handed. New values go on the END: the enum indexes the label list in
  // SettingsList.h and is what persists, so reordering would repoint saved settings.
  enum SIDE_BUTTON_LAYOUT {
    PREV_NEXT = 0,
    NEXT_PREV = 1,
    SIDE_BUTTONS_DISABLED = 2,
    NEXT_NEXT = 3,
    PREV_PREV = 4,
    SIDE_BUTTON_LAYOUT_COUNT
  };

  // Font family options (built-in fonts only; SD card fonts use sdFontFamilyName)
  enum FONT_FAMILY { NOTOSANS = 0, FONT_FAMILY_COUNT };
  static constexpr uint8_t LEGACY_NOTOSERIF = 0;
  // Persisted IDs stay stable even though the built-in menu now starts at zero.
  static constexpr uint8_t STORED_NOTOSANS = 1;
  static constexpr uint8_t LEGACY_OPENDYSLEXIC = 2;
  static constexpr uint8_t BUILTIN_FONT_COUNT = FONT_FAMILY_COUNT;
  // dictionaryFontFamily accepts the FONT_FAMILY values plus this sentinel, meaning
  // "use the reader's effective font" (SD family or built-in, per-book override included).
  // NOT a FONT_FAMILY member: buildFontFamilySetting() indexes SD families from
  // BUILTIN_FONT_COUNT, so growing that enum would shift every SD font's index.
  static constexpr uint8_t DICT_FONT_MATCH_READER = FONT_FAMILY_COUNT;
  // Legacy 1.4-and-earlier files stored the reader size as a 0..3 SMALL/MEDIUM/
  // LARGE/EXTRA_LARGE slot; fromJson()/ReaderSettingsIO fold that range up to the
  // point size it meant (see LEGACY_FONT_SIZE_MAX).
  static constexpr uint8_t LEGACY_FONT_SIZE_MAX = 3;
  static constexpr uint8_t DEFAULT_FONT_POINT_SIZE = 14;
  // Line height as a percent of font size.
  enum LINE_COMPRESSION {
    LINE_SPACING_100 = 0,
    LINE_SPACING_110 = 1,
    LINE_SPACING_120 = 2,
    LINE_SPACING_130 = 3,
    LINE_SPACING_145 = 4,
    LINE_SPACING_160 = 5,
    LINE_SPACING_175 = 6,
    LINE_COMPRESSION_COUNT
  };
  // Old named step -> percent step. legacySteps (4, 5 or 6) names the numbering:
  // Tight/Normal/Wide/Extra Wide, then Semi-Wide inserted at 2, then Relaxed inserted at 2.
  // Shared by settings.json and per-book reader_settings.bin so they cannot disagree.
  static uint8_t remapLegacyLineSpacing(uint8_t legacy, uint8_t legacySteps);
  enum PARAGRAPH_ALIGNMENT {
    JUSTIFIED = 0,
    LEFT_ALIGN = 1,
    CENTER_ALIGN = 2,
    RIGHT_ALIGN = 3,
    BOOK_STYLE = 4,
    PARAGRAPH_ALIGNMENT_COUNT
  };
  // Gap after each paragraph (see paragraphGapPx()): OFF indents first lines instead, ZERO
  // neither gaps nor indents, then 1..4 quarter-lines. Stored by index in settings.json,
  // reader_settings.bin and the section cache header.
  enum PARAGRAPH_SPACING {
    PARA_SPACING_OFF = 0,
    PARA_SPACING_ZERO = 1,
    PARA_SPACING_SMALL = 2,
    PARA_SPACING_NORMAL = 3,
    PARA_SPACING_LARGE = 4,
    PARA_SPACING_EXTRA = 5,
    PARAGRAPH_SPACING_COUNT
  };
  // First-line indent (see PARAGRAPH_INDENT_BOOK in ReaderRenderSpec.h): BOOK keeps the
  // spacing-level behaviour, OFF drops indents, then 1..5 spaces.
  enum PARAGRAPH_INDENT {
    PARA_INDENT_BOOK = 0,
    PARA_INDENT_OFF = 1,
    PARA_INDENT_1 = 2,
    PARA_INDENT_2 = 3,
    PARA_INDENT_3 = 4,
    PARA_INDENT_4 = 5,
    PARA_INDENT_5 = 6,
    PARAGRAPH_INDENT_COUNT
  };

  // Auto-sleep timeout options (in minutes)
  enum SLEEP_TIMEOUT {
    SLEEP_1_MIN = 0,
    SLEEP_5_MIN = 1,
    SLEEP_10_MIN = 2,
    SLEEP_15_MIN = 3,
    SLEEP_30_MIN = 4,
    SLEEP_TIMEOUT_COUNT
  };

  // E-ink refresh frequency (pages between full refreshes)
  enum REFRESH_FREQUENCY {
    REFRESH_1 = 0,
    REFRESH_5 = 1,
    REFRESH_10 = 2,
    REFRESH_15 = 3,
    REFRESH_30 = 4,
    REFRESH_60 = 5,
    REFRESH_NEVER = 6,
    REFRESH_FREQUENCY_COUNT
  };

  // Pages between maintenance refreshes while night mode is on. Night mode paints ~90%
  // of the panel black and page turns are FAST, which under-develops that black, so the
  // interval that suits day reading is usually too long here. SAME defers to
  // REFRESH_FREQUENCY; every other value replaces it outright for as long as night mode
  // is on.
  enum NIGHT_REFRESH_FREQUENCY {
    NIGHT_REFRESH_SAME = 0,
    NIGHT_REFRESH_1 = 1,
    NIGHT_REFRESH_3 = 2,
    NIGHT_REFRESH_5 = 3,
    NIGHT_REFRESH_10 = 4,
    NIGHT_REFRESH_15 = 5,
    NIGHT_REFRESH_FREQUENCY_COUNT
  };

  // When the first frame of a new screen is driven with the scrub instead of FAST
  // (ActivityManager::armEntryScrub, plus the dictionary's dict-exit / dict-miss scrubs).
  // A FAST screen change leaves the previous screen behind; the scrub erases it. NIGHT by
  // default on every board: X4/X4 Pro scrubs flash, and the UC8253 X3's Half bank pushes
  // unchanged pixels further the same way, so frequent day-mode scrubs build a ghost there.
  enum SCREEN_CHANGE_CLEAN {
    SCREEN_CLEAN_OFF = 0,
    SCREEN_CLEAN_NIGHT = 1,
    SCREEN_CLEAN_ALWAYS = 2,
    SCREEN_CHANGE_CLEAN_COUNT
  };
  // Word select scrubs every Nth repaint: its page and a parked gloss box stay on the glass while
  // every lookup repaints FAST around them.
  enum WORD_SELECT_CLEAN { WSC_5 = 0, WSC_8 = 1, WSC_15 = 2, WSC_30 = 3, WSC_NEVER = 4, WORD_SELECT_CLEAN_COUNT };

  // pagesUntilFullRefresh sentinels (negative so they never collide with a count):
  static constexpr int REFRESH_COUNTDOWN_DISABLED = -1;    // "Never" — no periodic maintenance
  static constexpr int REFRESH_COUNTDOWN_FORCE_FULL = -2;  // forced HALF scrub (residue/ghost cleanup)

  // Short power button press actions. PWR_CONFIRM exists for boards whose only
  // buttons are the page pair plus power (X4 Pro): it is how Confirm is reached
  // at all there, so it is the default on those boards.
  enum SHORT_PWRBTN {
    IGNORE = 0,
    SLEEP = 1,
    PAGE_TURN = 2,
    FORCE_REFRESH = 3,
    FOOTNOTES = 4,
    PWR_CONFIRM = 5,  // touch boards; a button board offers Go Home in this slot instead
    GO_HOME = 6,      // touch boards
    SHORT_PWRBTN_COUNT
  };

  // Control Center quick tiles (touch boards). The first four are the panel's own toggles;
  // the rest close the panel and run the matching reader action. Persisted indices: append only.
  enum PANEL_TILE : uint8_t {
    PANEL_TILE_NIGHT_MODE = 0,
    PANEL_TILE_REFRESH,
    PANEL_TILE_ORIENTATION,
    PANEL_TILE_TOUCH,
    PANEL_TILE_FOOTNOTES,
    PANEL_TILE_BOOKMARK,
    PANEL_TILE_DICTIONARY,
    PANEL_TILE_SYNC,
    PANEL_TILE_READER_MENU,
    PANEL_TILE_STATUS_BAR,
    PANEL_TILE_HOME,
    PANEL_TILE_TOP_BAR,
    PANEL_TILE_NONE,  // an empty slot
    PANEL_TILE_COUNT
  };

  // Manual "Refresh Screen" (power-button FORCE_REFRESH) clear mode. Drives the
  // whole-panel ghost clear (util/ScreenRefresh.h). HALF is the single-pass clean and the
  // default. FULL is the multi-cycle deep clean (GfxRenderer::deepCleanPanel, ~15s of
  // black/white flashing) — the only thing that releases image sticking already burned in,
  // as opposed to plain differential ghosting. Persisted under refreshScreenModeV2; the
  // older key also had a FAST value, which could not clear a ghost (see fromJson).
  enum REFRESH_SCREEN_MODE { RSM_HALF = 0, RSM_FULL = 1, REFRESH_SCREEN_MODE_COUNT };

  // Hide battery percentage
  enum HIDE_BATTERY_PERCENTAGE { HIDE_NEVER = 0, HIDE_READER = 1, HIDE_ALWAYS = 2, HIDE_BATTERY_PERCENTAGE_COUNT };

  // Page turn button long press behavior
  enum LONG_PRESS_BUTTON_BEHAVIOR {
    OFF = 0,
    CHAPTER_SKIP = 1,
    ORIENTATION_CHANGE = 2,
    // Hold left front button = toggle bookmark; hold right = sync progress.
    BOOKMARK_AND_SYNC = 3,
    LONG_PRESS_BUTTON_BEHAVIOR_COUNT
  };

  // UI Theme
  // COVER_GRID is 5, not upstream's 4: VEGA already owns 4 here and the value persists.
  enum UI_THEME { CLASSIC = 0, LYRA = 1, LYRA_3_COVERS = 2, ROUNDEDRAFF = 3, VEGA = 4, COVER_GRID = 5 };

  // Image rendering in EPUB reader
  // IMAGES_DISPLAY_BW lays images out like IMAGES_DISPLAY but draws them as the 1-bit
  // halftone, so image pages skip the grayscale image refresh.
  enum IMAGE_RENDERING {
    IMAGES_DISPLAY = 0,
    IMAGES_PLACEHOLDER = 1,
    IMAGES_SUPPRESS = 2,
    IMAGES_DISPLAY_BW = 3,
    IMAGE_RENDERING_COUNT
  };
  // B&W Dots differs from Gray (IMAGES_DISPLAY) only where Gray shows images in gray. The X3
  // always draws the 1-bit halftone, so there IMAGES_DISPLAY is labelled B&W Dots and the
  // separate option is hidden. The EEGO A4 and X4 Pro draw Gray with their 4-gray image waveform.
  static bool imagesBwDiffers();

  // How the reader menu opens: the classic full-screen list, or a toolbar
  // overlay (a bottom sheet with Contents / Text / More panels) painted over
  // the page.
  enum READER_MENU_STYLE { READER_MENU_LIST = 0, READER_MENU_TOOLBAR = 1, READER_MENU_STYLE_COUNT };

  // 1-bit halftone dither algorithm (X3). Applies to all images: EPUB images,
  // sleep wallpaper, BMP viewer. Both options are stateless ordered dithers.
  enum IMAGE_DITHER { DITHER_BLUE_NOISE = 0, DITHER_BAYER = 1, DITHER_ERROR_DIFFUSION = 2, IMAGE_DITHER_COUNT };

  // Midtone lift for the black-and-white wallpaper halftone, as an offset from the
  // panel's own baseline curve (kHalftoneToneX3 / kHalftoneToneX4) -- so one setting
  // means the same thing on every board and needs no board-conditional bound.
  // The halftone fakes tone with dot density, so this trades midtone brightness
  // against shadow detail. On the grayscale render it is a brightness curve ahead of the dither.
  enum WALLPAPER_TONE {
    WALLPAPER_TONE_DARKEST = 0,
    WALLPAPER_TONE_DARKER = 1,
    WALLPAPER_TONE_NORMAL = 2,  // the panel baseline
    WALLPAPER_TONE_LIGHTER = 3,
    WALLPAPER_TONE_LIGHTEST = 4,
    WALLPAPER_TONE_COUNT
  };
  // Gamma offset (x100) applied to the baseline per step. Higher gamma = darker
  // midtones, so the steps run downward from Darkest to Lightest.
  enum COVERS_STYLE : uint8_t { COVERS_DOTS = 0, COVERS_GRAY = 1, COVERS_SAME_AS_IMAGES = 2 };
  static constexpr int8_t WALLPAPER_TONE_GAMMA_OFFSET[WALLPAPER_TONE_COUNT] = {16, 8, 0, -8, -16};
  // Image Tone (stored as wallpaperTone) as a gamma x100: Darkest..Lightest = 132..68.
  int imageToneGammaX100() const {
    const uint8_t step = wallpaperTone < WALLPAPER_TONE_COUNT ? wallpaperTone : WALLPAPER_TONE_NORMAL;
    return 100 + WALLPAPER_TONE_GAMMA_OFFSET[step] * 2;
  }

  enum TILT_PAGE_TURN { TILT_OFF = 0, TILT_NORMAL = 1, TILT_NVERTED = 2, TILT_PAGE_TURN_COUNT };

  // Text rendering on X4. Off: solid-black text + 1-bit images (fast, no two-stage
  // flash). Antialiased: grey (AA) text + 4-level grey images. Sharp: true-black
  // text + 4-level grey images (grayscale pass runs only on pages with an image).
  enum TEXT_AA { TEXT_AA_OFF = 0, TEXT_AA_ANTIALIASED = 1, TEXT_AA_SHARP = 2, TEXT_AA_COUNT };

  // How a saved quote is marked on the page it was taken from. Highlight lays a 25% dither
  // band behind the words; Underline rules a 2px line under them, which leaves far less
  // charge on the panel and is the fallback if the band ghosts.
  enum QUOTE_STYLE { QUOTE_STYLE_OFF = 0, QUOTE_STYLE_UNDERLINE = 1, QUOTE_STYLE_HIGHLIGHT = 2, QUOTE_STYLE_COUNT };
  // How touch turns pages in the reader. Persisted by index, so 0/1 must keep
  // meaning Off/Tap: any further mode is APPENDED. Every consumer outside
  // detectTouchPageTurn() only asks "is this off?", so the extra modes need no
  // handling there.
  // Master reader-touch switch. The gesture choice per direction lives in
  // PAGE_TURN_GESTURE below; this only decides whether the reader listens at all.
  enum TOUCH_READER_CONTROLS { TOUCH_READER_OFF = 0, TOUCH_READER_ON = 1, TOUCH_READER_CONTROLS_COUNT };

  // Which gestures turn the page, chosen independently for each direction.
  // INVERTED_TAP is tap-only: either direction set to it mirrors the shared tap
  // zones (see ReaderUtils::detectTouchPageTurn).
  enum PAGE_TURN_GESTURE {
    TAP_AND_SWIPE = 0,
    TAP_ONLY = 1,
    SWIPE_ONLY = 2,
    INVERTED_TAP = 3,
    PAGE_TURN_GESTURE_DISABLED = 4,
    PAGE_TURN_GESTURE_COUNT
  };

  // How the reader menu opens on touch boards. Persisted under the legacy
  // "tapForReaderMenu" key, so an old save's 0/1 keeps its Off/Tap meaning.
  // SWIPE_UP is only offered on home-key boards, where Home lives on the
  // capacitive key and the bottom edge is free; see resolveShowReaderMenu().
  enum SHOW_READER_MENU { READER_MENU_OFF = 0, READER_MENU_TAP = 1, READER_MENU_SWIPE_UP = 2, SHOW_READER_MENU_COUNT };

  enum QUICK_RESUME_SLEEP_SCREEN {
    QUICK_RESUME_NEVER = 0,
    QUICK_RESUME_AFTER_TIMEOUT = 1,
    QUICK_RESUME_SLEEP_SCREEN_COUNT
  };

  // Dictionary-lookup flashcards (FlashcardReviewActivity): card front style, session size
  // and the Learning limit that paces new words (FlashcardDeck::newWordQuota).
  enum FLASHCARD_CARD_STYLE { FLASHCARD_STYLE_CLOZE = 0, FLASHCARD_STYLE_WORD_CONTEXT = 1, FLASHCARD_CARD_STYLE_COUNT };
  static constexpr uint8_t FC_SESSION_SIZES[] = {5, 10, 15, 20};
  static constexpr uint8_t FC_LEARNING_LIMITS[] = {10, 20, 30};
  // Today's words added to each review while reading (0 = off).
  static constexpr uint8_t FC_TODAY_WORDS[] = {0, 1, 2, 3};
  // Hours a Later on the book-open review prompt waits; 0 = until tomorrow.
  static constexpr uint8_t FC_ASK_AGAIN_HOURS[] = {1, 3, 6, 0};

  // Per-book reader settings override.
  // When active, SETTINGS.getReaderFontId(), getReaderLineCompression(), and the
  // three getReader*() accessors below return values from this struct instead of
  // the global members.  Never serialised to settings.json.
  // Holds an SD font family (folder) name plus its terminator; longer folders are not listed.
  static constexpr size_t SD_FONT_FAMILY_NAME_SIZE = 64;
  struct ReaderOverride {
    bool active = false;
    uint8_t fontFamily = NOTOSANS;
    // Per-book reader font size, an actual point size (matches CrossPointSettings::
    // fontPointSize). Persisted per-book by ReaderSettingsIO, which folds the legacy
    // 0..3 slot up on read.
    uint8_t fontPointSize = DEFAULT_FONT_POINT_SIZE;
    uint8_t lineSpacing = LINE_SPACING_120;
    uint8_t paragraphAlignment = JUSTIFIED;
    uint8_t hyphenationEnabled = 0;
    uint8_t paragraphSpacing = PARA_SPACING_NORMAL;
    uint8_t paragraphIndent = PARA_INDENT_BOOK;
    // Per-book screen margin (px). Snapshotted from the global screenMargin on first open,
    // like the font/spacing fields above; a concrete value, not an inherit sentinel.
    // Literal (not SCREEN_MARGIN_MIN) because that constant is declared later in the
    // enclosing class and is not visible in this nested default initializer.
    uint8_t screenMargin = 5;
    // Per-book top/bottom margin (px); SCREEN_MARGIN_SAME_AS_SIDES follows screenMargin.
    uint8_t screenMarginVertical = 0;
    char sdFontFamilyName[SD_FONT_FAMILY_NAME_SIZE] = "";
    // Per-book min-session threshold. 0xFF = inherit the global setting; otherwise an
    // index into CrossPointSettings::MIN_SESSION_SECONDS (0 = always commit). The field
    // name is kept for the settings/cache key, but it now holds an index, not minutes.
    static constexpr uint8_t MIN_SESSION_USE_GLOBAL = 0xFF;
    uint8_t minSessionMinutes = MIN_SESSION_USE_GLOBAL;
    // Word-select navigation axes. 0 = side buttons step rows and front Left/Right step
    // words; 1 = the two pairs trade axes, so the side buttons walk word by word (one
    // character at a time in CJK) and the front pair moves between rows. Per-book only:
    // there is no global counterpart, so a book that has never enabled it reads 0.
    uint8_t swapWordSelectAxes = 0;
    // Snapshotted from the globals on first open like the fields above (literals: the
    // constants are declared later in the enclosing class).
    uint8_t wordSpacing = 100;     // percent, WORD_SPACING_MIN..MAX
    uint8_t characterSpacing = 2;  // CHARACTER_SPACING_OFFSET-based, 0..CHARACTER_SPACING_MAX
    uint8_t textWeight = 3;        // TEXT_WEIGHT_OFFSET-based, 0..TEXT_WEIGHT_MAX
    uint8_t embeddedStyle = 1;     // use the book's CSS
    uint8_t publisherFonts = 1;    // PUBLISHER_FONTS enum
    uint8_t textAntiAliasing = 1;  // TEXT_AA enum
    uint8_t focusReadingEnabled = 0;
    uint8_t inlineGlossEnabled = 0;  // word-select gloss box; defaults to dictInlineGlossEnabled
    // Line spacing of the gloss box and definition page: a LINE_COMPRESSION index,
    // DICT_LINE_SPACING_GLOBAL (the global dictLineSpacingIdx) or DICT_LINE_SPACING_SAME_AS_TEXT.
    static constexpr uint8_t DICT_LINE_SPACING_GLOBAL = 0xFF;
    static constexpr uint8_t DICT_LINE_SPACING_SAME_AS_TEXT = 0xFE;
    uint8_t dictLineSpacing = DICT_LINE_SPACING_GLOBAL;
    // Definition font point size for this book, or DICT_FONT_SIZE_GLOBAL to use dictionaryFontPointSize.
    static constexpr uint8_t DICT_FONT_SIZE_GLOBAL = 0;
    uint8_t dictFontPointSize = DICT_FONT_SIZE_GLOBAL;
    // Definition character spacing for this book (CHARACTER_SPACING_OFFSET-based), or
    // DICT_CHAR_SPACING_GLOBAL to use dictCharacterSpacing.
    static constexpr uint8_t DICT_CHAR_SPACING_GLOBAL = 0xFF;
    uint8_t dictCharacterSpacing = DICT_CHAR_SPACING_GLOBAL;
    // Definition style for entries from the other-language dictionary of a zh/ja book: a value,
    // OTHER_DICT_GLOBAL (the global otherDict* setting) or OTHER_DICT_SAME_AS_MAIN (the three above).
    static constexpr uint8_t OTHER_DICT_GLOBAL = 0xFF;
    static constexpr uint8_t OTHER_DICT_SAME_AS_MAIN = 0xFE;
    uint8_t otherDictFontPointSize = OTHER_DICT_GLOBAL;  // point size
    uint8_t otherDictLineSpacing = OTHER_DICT_GLOBAL;    // LINE_COMPRESSION index
    uint8_t otherDictCharSpacing = OTHER_DICT_GLOBAL;    // CHARACTER_SPACING_OFFSET-based
    // Gap before each definition paragraph, in quarter lines (0..DICT_PARA_SPACING_MAX), or
    // DICT_PARA_SPACING_GLOBAL; the other-language one also takes OTHER_DICT_SAME_AS_MAIN.
    static constexpr uint8_t DICT_PARA_SPACING_GLOBAL = 0xFF;
    uint8_t dictParaSpacing = DICT_PARA_SPACING_GLOBAL;
    uint8_t otherDictParaSpacing = OTHER_DICT_GLOBAL;
    // Flashcard face style for this book: the global field's value, or CARD_STYLE_GLOBAL.
    static constexpr uint8_t CARD_STYLE_GLOBAL = 0xFF;
    uint8_t cardFontPointSize = CARD_STYLE_GLOBAL;
    uint8_t cardLineSpacingIdx = CARD_STYLE_GLOBAL;
    uint8_t cardCharSpacingIdx = CARD_STYLE_GLOBAL;
    uint8_t cardOtherFontPointSize = CARD_STYLE_GLOBAL;
    uint8_t cardStyle = CARD_STYLE_GLOBAL;  // FLASHCARD_STYLE
  };

  // Night mode: inverted output polarity for the whole UI, resolved once per render
  // by ActivityManager. The framebuffer stays in normal polarity — the panel driver
  // inverts on the way out — so it costs no extra buffer.
  uint8_t screenInverted = 0;

  // Sleep screen settings
  uint8_t sleepScreen = DARK;
  // When set, after a random /sleep-folder wallpaper was shown, the next wake offers
  // a keep/remove prompt for that image before landing on Home/Reader. Off by default.
  uint8_t reviewSleepImageOnWake = 0;
  // Sleep screen cover mode settings
  uint8_t sleepScreenCoverMode = FIT;
  // Sleep screen cover filter
  uint8_t sleepScreenCoverFilter = SAME_AS_IMAGES;
  // LEGACY: the single status-bar mode, read only to migrate a file older than the slot bars.
  uint8_t statusBar = FULL;
  uint8_t xtcStatusBarMode = XTC_STATUS_BAR_HIDE;
  // Reader status bars, slot by slot (persisted as "readerStatusBars"). The bottom default is
  // page marks, battery, light | chapter title | page count, percent.
  ReaderStatusBarConfig topStatusBar{};
  ReaderStatusBarConfig bottomStatusBar = [] {
    ReaderStatusBarConfig config;
    config.slots[ReaderStatusBarConfig::LEFT_FIRST] = ReaderStatusBarItem::PageMarks;
    config.slots[ReaderStatusBarConfig::LEFT_FIRST + 1] = ReaderStatusBarItem::Battery;
    config.slots[ReaderStatusBarConfig::LEFT_THIRD] = ReaderStatusBarItem::Light;
    config.slots[ReaderStatusBarConfig::CENTER] = ReaderStatusBarItem::ChapterTitle;
    config.slots[ReaderStatusBarConfig::RIGHT_FIRST] = ReaderStatusBarItem::ChapterPageCount;
    config.slots[ReaderStatusBarConfig::RIGHT_FIRST + 1] = ReaderStatusBarItem::BookProgress;
    return config;
  }();
  // The header status line on every screen but the reader (persisted as "headerStatusBar").
  HeaderStatusBarConfig headerStatusBar{};
  // Date format in the reader bars: 0="30 Jun", 1="Mon, 30 Jun", 2="30/06", 3="Mon, 30/06"
  uint8_t dateFormat = 0;
  // Date format in the header status line: same codes as dateFormat
  uint8_t homeTopBarDateFormat = 0;
  // Draw the header band (title, battery, WiFi, clock) on screens other than Home.
  // 0 collapses it everywhere else, handing its height back to the content.
  uint8_t topBarOtherScreens = 1;
  // LEGACY, kept for migration only: quarter-hour UTC offset biased by 48 (48 = UTC+0).
  // Superseded by clockTimezone; read once by timezones::activeIndex() when that is unset.
  uint8_t clockUtcOffsetQ = 48;
  // Clock display format: 0 = 24-hour, 1 = 12-hour
  uint8_t clockFormat = 0;
  // HalClock::TimeSeparator: gap around the clock's colon (0 none, 1 thin space, 2 space).
  uint8_t clockSeparator = 1;
  // Index into the timezone table (src/util/Timezones.cpp, append-only).
  // 255 = never chosen; falls back to the legacy UTC offset, then UTC.
  uint8_t clockTimezone = 255;
  // CLOCK_DST_MODE: follow the zone's DST rule, or force it on/off.
  uint8_t clockDst = CLOCK_DST_AUTO;
  // Set once an NTP sync succeeds. Used to skip re-syncing on every WiFi connect.
  // Resetting to 0 (e.g. via the web UI) forces a re-sync on next WiFi connect.
  uint8_t clockHasBeenSynced = 0;
  // How stale a successful NTP sync may get before the next Wi-Fi connection refreshes it,
  // as an index into CLOCK_RESYNC_DAYS.
  //
  // A board with a battery-backed RTC used to sync exactly once, ever. That rationale was
  // written for the X3's DS3231, a TCXO good to ~2 ppm (about a minute a year). The X4 Pro's
  // BM8563 has no temperature compensation and runs off a plain 32.768 kHz crystal -- tens of
  // ppm, roughly a minute a month, worse away from room temperature -- so "once" leaves the
  // clock visibly wrong after a season. Boards with no RTC ignore this: they already sync
  // whenever the system clock reads invalid, which is every deep sleep.
  static constexpr uint8_t CLOCK_RESYNC_DAYS[] = {1, 3, 7, 15};
  static constexpr uint8_t CLOCK_RESYNC_COUNT = 4;
  uint8_t clockResyncDays = 2;  // 7 days
  // UTC epoch of the last successful NTP sync; 0 = never (or a pre-upgrade settings file).
  // uint32_t, so it is persisted by hand in toJson/fromJson rather than the uint8_t table.
  uint32_t clockLastSyncEpoch = 0;
  // Text rendering settings
  uint8_t paragraphSpacing = PARA_SPACING_NORMAL;       // PARAGRAPH_SPACING enum
  uint8_t paragraphIndent = PARA_INDENT_BOOK;           // PARAGRAPH_INDENT enum
  uint8_t textAntiAliasing = TEXT_AA_ANTIALIASED;       // TEXT_AA enum (0=Off,1=Antialiased,2=Sharp)
  uint8_t quoteHighlightStyle = QUOTE_STYLE_HIGHLIGHT;  // QUOTE_STYLE enum
  // Underline words looked up in the dictionary, on the page they were looked up on.
  uint8_t lookupUnderline = 1;
  // Page turns after a jump (link, contents, %, bookmark...) before Back stops returning, and
  // after going back to a jump mark, before the other marks are cleared.
  static constexpr uint8_t JUMP_BACK_PAGES_MIN = 1;
  static constexpr uint8_t JUMP_BACK_PAGES_MAX = 15;  // 15 choices: fits OptionPopup::MAX_OPTIONS
  uint8_t jumpBackPages = 5;
  // Show the reading-session summary when a book is closed.
  uint8_t readingSummary = 1;
  // Short power button click behaviour
  uint8_t shortPwrBtn = IGNORE;
  uint8_t homeButtonTapAction = static_cast<uint8_t>(HomeButtonAction::Home);
  uint8_t homeButtonDoubleTapAction = static_cast<uint8_t>(HomeButtonAction::ToggleFrontlight);
  uint8_t homeButtonLongPressAction = static_cast<uint8_t>(HomeButtonAction::ReaderMenu);
  // A double click of POWER runs this HomeButtonAction (not on Home-key boards, except EEGO A4).
  // Ignore = off. While one is set, a single click's shortPwrBtn action waits out the double-click
  // window. X4 Pro and EEGO A4 default to ToggleFrontlight (seeded in setup()).
  uint8_t powerDoubleClickAction = static_cast<uint8_t>(HomeButtonAction::Ignore);
  // Boards without a Home key: a double click of BACK in the reader runs this HomeButtonAction.
  // Ignore = off. While one is set, a single Back in the reader waits out the double-click window.
  uint8_t backDoubleClickAction = static_cast<uint8_t>(HomeButtonAction::Ignore);
  // Control Center tiles, in grid order (PANEL_TILE enum).
  uint8_t panelTile1 = PANEL_TILE_NIGHT_MODE;
  uint8_t panelTile2 = PANEL_TILE_REFRESH;
  uint8_t panelTile3 = PANEL_TILE_ORIENTATION;
  uint8_t panelTile4 = PANEL_TILE_TOUCH;
  uint8_t panelTile5 = PANEL_TILE_BOOKMARK;
  // The square after the Warmth slider (boards with warmth and touch), matching the light button.
  uint8_t panelTileWarmth = PANEL_TILE_HOME;
  // EPUB reading orientation settings
  // 0 = portrait (default), 1 = landscape clockwise, 2 = inverted, 3 = landscape counter-clockwise
  uint8_t orientation = PORTRAIT;
  // Non-reader UI orientation (Home/Browser/Stats/etc.) — independent of the reader's orientation
  uint8_t displayOrientation = PORTRAIT;
  // Button layouts (front layout retained for migration only)
  uint8_t frontButtonLayout = BACK_CONFIRM_LEFT_RIGHT;
  uint8_t sideButtonLayout = PREV_NEXT;
  uint8_t frontButtonFollowOrientation = 0;
  // Front button remap (logical -> hardware)
  // Used by MappedInputManager to translate logical buttons into physical front buttons.
  uint8_t frontButtonBack = FRONT_HW_BACK;
  uint8_t frontButtonConfirm = FRONT_HW_CONFIRM;
  uint8_t frontButtonLeft = FRONT_HW_LEFT;
  uint8_t frontButtonRight = FRONT_HW_RIGHT;
  // LandscapeCW front button override (logical -> hardware). Default = factory
  // order so behavior is unchanged until the user configures the CW remap. Used
  // as-is in CW; the "Orient front buttons" swap does not apply in CW (only in
  // PortraitInverted / LandscapeCounterClockwise).
  uint8_t frontButtonBackCW = FRONT_HW_BACK;
  uint8_t frontButtonConfirmCW = FRONT_HW_CONFIRM;
  uint8_t frontButtonLeftCW = FRONT_HW_LEFT;
  uint8_t frontButtonRightCW = FRONT_HW_RIGHT;
  // LandscapeCW: swap the two side buttons (reader page-turn + menu Up/Down). Off by default.
  uint8_t swapSideButtonsCW = 0;
  // Reader font settings
  uint8_t fontFamily = NOTOSANS;
  // Point size of the reader font. Only sizes the active family actually ships
  // are selectable; SdCardFontSystem::ensureLoaded() snaps this to the nearest
  // available size (and persists the snap) whenever the family changes.
  uint8_t fontPointSize = DEFAULT_FONT_POINT_SIZE;
  uint8_t lineSpacing = LINE_SPACING_120;
  uint8_t paragraphAlignment = JUSTIFIED;
  // Definition viewer font: a built-in family, or DICT_FONT_MATCH_READER to follow the
  // reader's family (the only way to render definitions in an SD family — see
  // getDefinitionFontId()). dictionaryFontPointSize applies in every mode, including that one.
  uint8_t dictionaryFontFamily = NOTOSANS;
  // Point size of the definition font, DICT_FONT_POINT_MIN..MAX. Each family snaps it to the
  // sizes it has: built-ins to 12/14/16/18, a .cpfont to its files, a TTF renders it exactly.
  static constexpr uint8_t DICT_FONT_POINT_MIN = 8;
  static constexpr uint8_t DICT_FONT_POINT_MAX = 22;
  uint8_t dictionaryFontPointSize = DEFAULT_FONT_POINT_SIZE;
  // Dictionary-lookup flashcards: card front style, session size (index into
  // FC_SESSION_SIZES) and Learning limit (index into FC_LEARNING_LIMITS). Chosen on the
  // review overview and in Text Settings > Cards (not in SettingsList).
  uint8_t flashcardCardStyle = FLASHCARD_STYLE_WORD_CONTEXT;
  uint8_t flashcardSessionSizeIdx = 1;    // 10 cards
  uint8_t flashcardLearningLimitIdx = 1;  // 20 words
  uint8_t flashcardTodayWordsIdx = 2;     // 2 words
  // Opening a book with cards ready offers a review; Later waits FC_ASK_AGAIN_HOURS.
  uint8_t flashcardAskOnOpen = 1;
  uint8_t flashcardAskAgainIdx = 1;  // 3 hours
  int flashcardAskAgainHours() const {
    return FC_ASK_AGAIN_HOURS[flashcardAskAgainIdx < std::size(FC_ASK_AGAIN_HOURS) ? flashcardAskAgainIdx : 1];
  }
  int flashcardTodayWords() const {
    return FC_TODAY_WORDS[flashcardTodayWordsIdx < std::size(FC_TODAY_WORDS) ? flashcardTodayWordsIdx : 2];
  }
  int flashcardSessionSize() const {
    return FC_SESSION_SIZES[flashcardSessionSizeIdx < std::size(FC_SESSION_SIZES) ? flashcardSessionSizeIdx : 1];
  }
  int flashcardLearningLimit() const {
    return FC_LEARNING_LIMITS[flashcardLearningLimitIdx < std::size(FC_LEARNING_LIMITS) ? flashcardLearningLimitIdx
                                                                                        : 1];
  }
  // Auto-sleep timeout setting (default 10 minutes). Legacy sleepTimeout enum values are migration-only.
  uint8_t sleepTimeoutMinutes = 10;
  // When on, a manual power-button sleep from the reader offers to KOReader-sync first
  // (never on auto-sleep timeout). Off by default — opt-in.
  uint8_t syncPromptOnSleep = 0;
  // When on, opening (or waking into) a book offers to KOReader-sync first if enough reading
  // has accrued since the last sync. Shares the syncPromptMinutesIdx threshold. Off by default.
  uint8_t syncPromptOnOpen = 0;
  // Only show that prompt once this much reading time has accrued since the last successful
  // sync of the open book. Stored as an index into SYNC_PROMPT_MINUTES (default index 1 = 5 min).
  uint8_t syncPromptMinutesIdx = 1;
  // E-ink refresh frequency (default 15 pages)
  uint8_t refreshFrequency = REFRESH_15;
  // Refresh frequency used instead while night mode is on (default 5 pages)
  uint8_t nightRefreshFrequency = NIGHT_REFRESH_5;
  // EEGO A4 diagnostic: fast-page held-black drive + VCOM (A=0 .. F=5); B = the tuned default.
  uint8_t nightHeldDrive = 3;
  // EEGO A4 diagnostic: cleanup refresh variant (A=0 .. E=4).
  uint8_t cleanRefreshTest = 0;
  // EEGO A4 diagnostic: fast-page frame cap (A stock 50/36, B 36, C 30, D 24).
  uint8_t fastSpeedTest = 0;
  uint8_t grayLutTest = 0;  // EEGO diagnostic: 4-gray waveform variant
  // Scrub the first frame of a new screen
  uint8_t screenChangeClean = SCREEN_CLEAN_NIGHT;
  // Word-select repaints between scrubs
  uint8_t wordSelectClean = WSC_30;
  // Manual "Refresh Screen" clear mode (default HALF: the only single pass that scrubs)
  uint8_t refreshScreenMode = RSM_HALF;
  uint8_t hyphenationEnabled = 0;
  // Manga reader: show a panel turned 90 degrees when that makes it bigger.
  uint8_t rotateMangaPanels = 1;
  // Manga reader: the forward key goes back and the back key forward (right-to-left books).
  uint8_t reversePageTurn = 0;
  // Manga reader, X4 Pro and EEGO with Images = Gray: Full = the panel's 4-gray picture waveform
  // (flashes); Soft = a fast B/W page plus the reading gray overlay (no flash, fewer tones).
  enum MANGA_GRAY : uint8_t { MANGA_GRAY_FULL = 0, MANGA_GRAY_SOFT, MANGA_GRAY_COUNT };
  uint8_t mangaGray = MANGA_GRAY_FULL;
  // Manga reader: the page list of a volume without contents shows each page's first panel.
  uint8_t mangaPageThumbs = 1;
  // Reader word spacing, a percent of the font's natural space advance.
  static constexpr uint8_t WORD_SPACING_MIN = 50;
  static constexpr uint8_t WORD_SPACING_MAX = 200;
  static constexpr uint8_t WORD_SPACING_STEP = 25;
  uint8_t wordSpacing = 100;
  // Reader letter tracking. Stored unsigned so it persists like every other setting;
  // 0..7 maps to -2..+5 px through getCharacterSpacing().
  static constexpr uint8_t CHARACTER_SPACING_OFFSET = 2;
  static constexpr uint8_t CHARACTER_SPACING_MAX = 7;
  uint8_t characterSpacing = CHARACTER_SPACING_OFFSET;
  // Character spacing of the definition page and gloss box, same encoding as characterSpacing.
  uint8_t dictCharacterSpacing = CHARACTER_SPACING_OFFSET;
  // Global dictionary style defaults the per-book rows inherit. Index-coded so 0 is the
  // fallback: dictLineSpacingIdx 0 = same as the text, i = LINE_COMPRESSION index i-1.
  // otherDict*: 0 = same as the main dictionary style; font size is a point size, line and
  // character spacing are index+1 like dictLineSpacingIdx.
  uint8_t dictLineSpacingIdx = 0;
  uint8_t otherDictFontPointSize = 0;
  uint8_t otherDictLineSpacingIdx = 0;
  uint8_t otherDictCharSpacingIdx = 0;
  // Definition paragraph gap in quarter lines, 0..DICT_PARA_SPACING_MAX. The other-language one
  // is index+1 like otherDictLineSpacingIdx (0 = same as the main dictionary).
  static constexpr uint8_t DICT_PARA_SPACING_MAX = 4;
  uint8_t dictParaSpacing = 0;
  uint8_t otherDictParaSpacingIdx = 0;
  // Flashcard face style (Text Settings > Cards); a book may override each (ReaderOverride). 0 = same as the main
  // dictionary style; otherwise a point size, and line/character spacing index+1 like dictLineSpacingIdx.
  uint8_t cardFontPointSize = 0;
  uint8_t cardLineSpacingIdx = 0;
  uint8_t cardCharSpacingIdx = 0;
  // Card text in a language other than the book's (a bilingual book's translation):
  // CARD_OTHER_SAME_AS_BOOK = the book's own other-language size, CARD_OTHER_SAME_AS_CARD = the
  // card size, else a point size.
  static constexpr uint8_t CARD_OTHER_SAME_AS_BOOK = 0;
  static constexpr uint8_t CARD_OTHER_SAME_AS_CARD = 1;
  uint8_t cardOtherFontPointSize = CARD_OTHER_SAME_AS_BOOK;
  // Global default of ReaderOverride::swapWordSelectAxes, copied into a book on first open.
  uint8_t swapWordSelectAxes = 0;
  // Text Settings > Lang: the defaults a book follows until its Text panel sets its own (cjk.bin).
  enum LANG_VERTICAL : uint8_t { LANG_VERTICAL_AUTO = 0, LANG_VERTICAL_ON = 1, LANG_VERTICAL_OFF = 2 };
  uint8_t langVertical = LANG_VERTICAL_AUTO;
  uint8_t langFurigana = 1;
  uint8_t langFuriganaSize = 1;         // ruby::SIZE_SCALES index: 40/50/60/70 %
  uint8_t otherLangPercent = 0;         // OtherLanguage::PERCENTS; 0 = the book's CSS
  uint8_t otherLangLineSpacingIdx = 0;  // 0 = as the text, else LINE_COMPRESSION index + 1
  uint8_t otherLangCharSpacingIdx = 0;  // 0 = as the text, else characterSpacing value + 1
  uint8_t otherLangParaSpacingIdx = 0;  // 0 = as the text, else a PARAGRAPH_SPACING level (ZERO..EXTRA)
  // Stroke thickness of TTF/OTF reader fonts. Stored unsigned; 0..6 maps to -3..+3 steps
  // (0 = the design weight) through getReaderTextWeight().
  static constexpr uint8_t TEXT_WEIGHT_OFFSET = 3;
  static constexpr uint8_t TEXT_WEIGHT_MAX = 6;
  uint8_t textWeight = TEXT_WEIGHT_OFFSET;

  // Fonts the book embeds (@font-face), PSRAM builds only: none, all but the book's body font
  // (headings, titles, letters in their own face), or all.
  enum PUBLISHER_FONTS : uint8_t { PUBLISHER_FONTS_OFF = 0, PUBLISHER_FONTS_ACCENTS = 1, PUBLISHER_FONTS_ALL = 2 };
  static constexpr uint8_t PUBLISHER_FONTS_MAX = PUBLISHER_FONTS_ALL;
  uint8_t publisherFonts = PUBLISHER_FONTS_ACCENTS;

  // Reader screen margin (px inside the bezel clearance). Choices: SCREEN_MARGIN_MIN, a tight
  // edge for reading straight on, then SCREEN_MARGIN_RAMP_START..MAX in SCREEN_MARGIN_STEP steps.
  static constexpr uint8_t SCREEN_MARGIN_MIN = 3;
  static constexpr uint8_t SCREEN_MARGIN_RAMP_START = 5;
  static constexpr uint8_t SCREEN_MARGIN_MAX = 40;
  static constexpr uint8_t SCREEN_MARGIN_STEP = 5;
  static constexpr int SCREEN_MARGIN_OPTION_COUNT =
      1 + (SCREEN_MARGIN_MAX - SCREEN_MARGIN_RAMP_START) / SCREEN_MARGIN_STEP;
  static constexpr uint8_t screenMarginOption(const int index) {
    return index <= 0 ? SCREEN_MARGIN_MIN
                      : static_cast<uint8_t>(SCREEN_MARGIN_RAMP_START + (index - 1) * SCREEN_MARGIN_STEP);
  }
  // Index of the choice at or below `margin` (a stale off-ramp value lands on its neighbour).
  static constexpr int screenMarginIndex(const uint8_t margin) {
    if (margin < SCREEN_MARGIN_RAMP_START) return 0;
    const int clamped = margin > SCREEN_MARGIN_MAX ? SCREEN_MARGIN_MAX : margin;
    return 1 + (clamped - SCREEN_MARGIN_RAMP_START) / SCREEN_MARGIN_STEP;
  }
  uint8_t screenMargin = SCREEN_MARGIN_RAMP_START;
  // Top/bottom margin (px). SCREEN_MARGIN_SAME_AS_SIDES (the default) follows screenMargin, so
  // settings from before the split read unchanged.
  static constexpr uint8_t SCREEN_MARGIN_SAME_AS_SIDES = 0;
  uint8_t screenMarginVertical = SCREEN_MARGIN_SAME_AS_SIDES;
  // Hide battery percentage
  uint8_t hideBatteryPercentage = HIDE_NEVER;
  // Long-press behavior for FRONT page-turn buttons (Left/Right)
  uint8_t longPressButtonBehavior = OFF;
  // Long-press behavior for SIDE page-turn buttons (PageBack/PageForward)
  uint8_t sideLongPressButtonBehavior = OFF;
  // UI Theme
  uint8_t uiTheme = LYRA;
  // Sunlight fading compensation
  uint8_t fadingFix = 0;
  // Use book's embedded CSS styles for EPUB rendering (1 = enabled, 0 = disabled)
  uint8_t embeddedStyle = 1;
  // Focus Reading - emphasizes the first part of words with bold
  uint8_t focusReadingEnabled = 0;
  uint8_t readerMenuStyle = READER_MENU_LIST;
  // SD card font family name (empty = use built-in fontFamily)
  char sdFontFamilyName[SD_FONT_FAMILY_NAME_SIZE] = "";
  // Vector SD family drawn for menus and headers ("" = built-in). PSRAM boards only.
  char uiFontFamilyName[SD_FONT_FAMILY_NAME_SIZE] = "";
  // Pinned fonts in the Font Family picker: newline-separated set of font keys
  // (built-in = "@b<index>", SD = "@s<familyName>"). Pinned fonts sort first.
  // 256 bytes covers ~8 typical SD names; appends are bounds-checked.
  char pinnedFonts[256] = "";
  // The font a book starts with on first open, by its language: a font key as pinnedFonts
  // spells it ("@b1" Noto Sans, "@s<family>" SD), or empty for the font above.
  enum BOOK_FONT_LANG : uint8_t { BOOK_FONT_LANG_OTHER, BOOK_FONT_LANG_JA, BOOK_FONT_LANG_ZH, BOOK_FONT_LANG_COUNT };
  static constexpr size_t BOOK_FONT_KEY_SIZE = SD_FONT_FAMILY_NAME_SIZE + 2;  // "@s" prefix
  // settings.json key per slot, shared by the Settings rows.
  static constexpr const char* BOOK_FONT_JSON_KEYS[BOOK_FONT_LANG_COUNT] = {"bookFontEn", "bookFontJa", "bookFontZh"};
  char bookLangFont[BOOK_FONT_LANG_COUNT][BOOK_FONT_KEY_SIZE] = {};
  // Master switch for all SD-card plugin discovery/execution. New installs keep
  // this disabled; settings migration enables it when pre-existing plugin files
  // are found so a firmware update never silently disables an existing setup.
  uint8_t pluginsEnabled = 0;
  // User hid the Plugin Hub install row; cleared when plugins are turned back on.
  uint8_t pluginHubPromptHidden = 0;
  // Show hidden files/directories (starting with '.') in the file browser (0 = hidden, 1 = show)
  uint8_t showHiddenFiles = 0;
  // Show each file's extension in the file browser (0 = name only, 1 = full file name)
  uint8_t showFileExtensions = 0;
  // How the Recent Books screen renders: a list, or a bookshelf of cover
  // thumbnails at the given column count. The shelf column count is folded into
  // this one enum so the Settings row and the on-screen picker share it.
  static constexpr uint8_t RECENT_VIEW_LIST = 0;
  static constexpr uint8_t RECENT_VIEW_SHELF_2COL = 1;
  static constexpr uint8_t RECENT_VIEW_SHELF_3COL = 2;
  static constexpr uint8_t RECENT_VIEW_COUNT = 3;
  uint8_t recentBooksView = RECENT_VIEW_LIST;
  // Home and Library covers in 4-gray (X4 Pro, EEGO A4): 2-bit thumbnails plus a gray pass.
  // Home/Library covers: COVERS_* (dots, gray, or whatever Book Pictures uses).
  uint8_t grayCovers = 0;
  // Remove a book from the Recent Books list when its End-of-Book screen is reached (0 = off, 1 = on)
  uint8_t removeReadBooksFromRecents = 0;
  // Move epub to /Read/ folder on SD card when finished (0 = disabled, 1 = enabled)
  uint8_t moveFinishedToReadFolder = 0;
  // On-disk filename format for OPDS downloads. See OpdsFilenameFormat in util/OpdsFilename.h
  // (0=Author-Title, 1=Title-Author, 2=Title). Default 1 preserves this branch's long-standing
  // "Title - Author.epub" download convention. Edited from the OPDS server list + web UI;
  // category-less SettingInfo::Enum keeps it off the on-device Settings screen.
  uint8_t opdsFilenameFormat = 1;
  // Write diagnostic logs to /opds_debug.txt on the SD card (0 = off, 1 = on). Off by
  // default: a diagnostic, and avoids SD wear. Drives SdDebugLog's master switch.
  uint8_t sdCardLogging = 0;
  // Minimum session duration before reading time is committed to stats, as an index
  // into MIN_SESSION_SECONDS (0 = always commit, the default). Sessions whose effective
  // (idle-capped) time is shorter are discarded. Field name kept for the settings key,
  // but it holds an index, not minutes.
  uint8_t minSessionMinutes = 0;
  // Index -> seconds for minSessionMinutes (global) and ReaderOverride::minSessionMinutes.
  // Index 0 = always (no minimum). Ladder: Off/always, 15s, 30s, 1m, 2m, 5m.
  static constexpr uint16_t MIN_SESSION_SECONDS[] = {0, 15, 30, 60, 120, 300};
  // Idle-page cap for reading stats. A page held longer than PAGE_IDLE_THRESHOLD_SECONDS
  // (60s) is treated as idle/AFK and contributes only the capped seconds to recorded
  // reading time instead of full wall-clock. Stored as an index into PAGE_IDLE_CAP_SECONDS;
  // 0 = Off (no cap, full wall-clock — the legacy behaviour).
  uint8_t pageIdleCapSeconds = 0;
  // Index -> seconds mapping for pageIdleCapSeconds. Index 0 = Off.
  static constexpr uint16_t PAGE_IDLE_CAP_SECONDS[] = {0, 15, 30, 45, 60};
  // A page dwell beyond this is considered idle and gets capped (when the cap is enabled).
  static constexpr uint32_t PAGE_IDLE_THRESHOLD_SECONDS = 60;
  // Dictionary/highlight word-select marker placement by current-page dwell. When enabled, the
  // initial word-select marker starts near the top of the page for a short dwell, the middle for
  // a medium dwell, and lower for a long dwell (eyes assumed to have moved down the page). Dwell is
  // idle-adjusted via the pageIdleCapSeconds cap above. 0 = off (always centre, legacy behaviour).
  uint8_t dictMarkerDwellEnabled = 0;
  // Dwell thresholds, stored as indices into the seconds tables below: dwell <= T1 -> top,
  // dwell <= T2 -> middle, otherwise bottom.
  uint8_t dictMarkerT1Idx = 1;  // default 5s
  uint8_t dictMarkerT2Idx = 2;  // default 12s
  static constexpr uint16_t DICT_MARKER_T1_SECONDS[] = {3, 5, 8, 10};
  static constexpr uint16_t DICT_MARKER_T2_SECONDS[] = {7, 9, 12, 15};
  // Inline gloss box: while word-select is open, look the highlighted token up on every cursor
  // move and show up to three rows of it in a box over the page, so Left/Right becomes "scan and
  // read" instead of select-Confirm-read-Back. Only ever active for plain-text ("st-"/type-'m')
  // dictionaries — see DictionaryWordSelectActivity::initGloss, which declines everything else.
  // 0 = off. Default off until the on-device timings are in; see DICT_GLOSS_TRACE.
  uint8_t dictInlineGlossEnabled = 0;
  // Reading-progress save debounce: write /progress.bin only every N page turns (plus a flush on
  // reader exit / sleep) to cut SD wear. Stored as an index into PROGRESS_SAVE_PAGES. Index 0 = 1
  // (save every turn, the safest legacy behaviour — no progress loss on hard power-off).
  uint8_t progressSaveIntervalIdx = 0;
  static constexpr uint16_t PROGRESS_SAVE_PAGES[] = {1, 5, 10, 15, 30};
  // Short press Back goes to file browser instead of home (0 = disabled, 1 = enabled)
  uint8_t backShortToFileBrowser = 0;
  // Image rendering mode in EPUB reader
  uint8_t imageRendering = IMAGES_DISPLAY;
  // 1-bit halftone dither algorithm for all images (X3): blue noise vs Bayer
  uint8_t imageDither = DITHER_BLUE_NOISE;
  // Wallpaper halftone midtone lift, relative to the panel baseline
  uint8_t wallpaperTone = WALLPAPER_TONE_NORMAL;
  // Lookup history entry cap (direct value)
  static constexpr uint8_t HIST_CAP_MIN = 25;
  static constexpr uint8_t HIST_CAP_MAX = 225;  // highest finite cap
  static constexpr uint8_t HIST_CAP_STEP = 25;
  static constexpr uint8_t HIST_CAP_DEFAULT = 100;
  // Sentinel one step above HIST_CAP_MAX: history grows without eviction. Only
  // RAM-safe because the history-list UI pages a fixed window (never materializes
  // the whole file). See LookupHistory / LookedUpWordsActivity.
  static constexpr uint8_t HIST_CAP_UNLIMITED = HIST_CAP_MAX + HIST_CAP_STEP;  // 250
  uint8_t lookupHistoryCap = HIST_CAP_DEFAULT;
  // Minutes before looking the same word up again counts as a new enrollment. Inside the
  // window a re-lookup leaves the card exactly as it is (no count bump, no deck rewrite);
  // 0 disables the window so every lookup counts, which is how the deck behaved before.
  // Minutes rather than seconds because the window is measured on millis() and only has to
  // cover "I read this passage twice".
  static constexpr uint8_t FC_RECOUNT_MIN = 0;  // 0 = off
  static constexpr uint8_t FC_RECOUNT_MAX = 60;
  static constexpr uint8_t FC_RECOUNT_STEP = 5;
  static constexpr uint8_t FC_RECOUNT_DEFAULT = 5;
  uint8_t flashcardRecountMins = FC_RECOUNT_DEFAULT;
  // Inline flashcard review ("review while reading"): after this much reading time in a
  // book, a forward page turn opens a short review of due cards before the next page.
  // Index into FC_INLINE_MINUTES; index 0 is the Off sentinel, so the feature ships
  // disabled and nothing interrupts reading until it is switched on.
  static constexpr uint8_t FC_INLINE_MINUTES[] = {0, 1, 5, 10, 15, 20, 30};
  uint8_t flashcardInlineMinutesIdx = 0;
  // Cards per inline review. Deliberately small: this interrupts reading, so the point is a
  // handful of cards, not a full session (the reader-menu review is still there for that).
  // Index into FC_INLINE_CARDS, like the interval above -- an index-valued ENUM renders as a
  // selection popup and keeps the index-based contract the web settings UI expects, which a
  // raw 1..10 VALUE (cycled in place on Confirm) would not.
  static constexpr uint8_t FC_INLINE_CARDS[] = {1, 2, 3, 5, 10};
  uint8_t flashcardInlineCardsIdx = 2;  // default 3 cards
  // Translate Page's target language: an index into translation::TARGET_LANGUAGES, or
  // TARGET_CUSTOM for gemini.lang (0 = English).
  uint8_t translationTarget = 0;
  // When the active dictionary misses, probe the exact word in each other dictionary of the same
  // category (DictionaryRegistry::nameIsStGroup) before falling back to stems / alt forms /
  // suggestions. Off by default: it only ever costs time on the miss path, which is already the
  // slowest one, and the gain depends on having several dictionaries of one kind installed.
  uint8_t dictFallbackGroup = 0;
  // Action triggered by holding Confirm in the reader.
  // OFF: no action (default). BOOKMARK: add bookmark @ BOOKMARK_HOLD_MS (400ms).
  // DICTIONARY: open word-select @ Dictionary::LONG_PRESS_MS (400ms, requires per-book dictionary).
  // Function run by a hold of Confirm, or of the capacitive Home key on boards
  // that have one. Persisted by index, so 0/1/2 keep their meaning and any new
  // function is APPENDED. HOLD_CONFIRM_READER_MENU is offered only on home-key
  // boards (SettingsList.h): elsewhere it would duplicate the Confirm tap.
  enum HOLD_CONFIRM_ACTION : uint8_t {
    HOLD_CONFIRM_OFF = 0,
    HOLD_CONFIRM_BOOKMARK = 1,
    HOLD_CONFIRM_DICTIONARY = 2,
    HOLD_CONFIRM_KOSYNC = 3,
    HOLD_CONFIRM_READER_MENU = 4,
    HOLD_CONFIRM_REFRESH_SCREEN = 5,
    HOLD_CONFIRM_FOOTNOTES = 6,
    HOLD_CONFIRM_ACTION_COUNT
  };
  uint8_t holdConfirmAction = HOLD_CONFIRM_OFF;
  // Tilt-based page turning (X3 only — requires QMI8658 IMU)
  uint8_t tiltPageTurn = TILT_OFF;
  // Touch screen reader zones/gestures on boards with a touch controller.
  uint8_t touchReaderControls = TOUCH_READER_ON;
  // Per-direction page-turn gestures (PAGE_TURN_GESTURE). Both default to
  // Tap & Swipe: taps alone were the old TOUCH_READER_ON behaviour, and the
  // swipes are additive on top of them.
  uint8_t pageTurnGesture = TAP_AND_SWIPE;
  uint8_t previousPageGesture = TAP_AND_SWIPE;
  // Reader menu open gesture (SHOW_READER_MENU: off / center tap / bottom-edge
  // up-swipe). Only surfaced on home-key boards; elsewhere the bottom edge is
  // already the Home gesture, so a stored SWIPE_UP resolves back to Tap rather
  // than leaving the menu unreachable (settings.json is board-independent here,
  // so a value written on one board really does travel to another).
  uint8_t showReaderMenu = READER_MENU_TAP;
  // Frontlight quick-panel state, on boards that have a frontlight.
  uint8_t frontlightBrightness = 60;
  uint8_t frontlightWarmth = 50;  // 0 = cool .. 100 = warm
  uint8_t frontlightOn = 0;
  // Restore the saved on/off state after a normal boot or wake. Brightness and
  // warmth are always remembered even when this is disabled.
  uint8_t frontlightRestoreOnWake = 1;
  // X4 Pro: a double click of POWER toggles the frontlight. On by default -- this was
  // the unconditional behaviour before the setting existed.
  // Language setting (Language enum index, default 0 = EN)
  uint8_t language = 0;
  // Keyboard layouts the user can reach, using keyboard_layouts::ALL table bits.
  // 0 means "not configured", resolved to the UI language's layout plus English.
  // Any other value is an explicit choice and is used as-is: the language of the
  // books someone reads is not necessarily the language of their UI.
  // See keyboard_layouts:: for the bit assignment and the defaulting rules.
  uint16_t keyboardLayouts = 0;
  // Quick Resume: keep current content visible with moon icon instead of showing a static sleep screen.
  uint8_t quickResumeSleepScreen = QUICK_RESUME_NEVER;

  static constexpr uint8_t MIN_SLEEP_TIMEOUT_MINUTES = 1;
  static constexpr uint8_t SLEEP_TIMEOUT_NEVER_MINUTES = 31;
  static constexpr uint8_t MAX_SLEEP_TIMEOUT_MINUTES = SLEEP_TIMEOUT_NEVER_MINUTES;

  // Reading-minutes-since-last-sync thresholds for the "sync before sleep" prompt.
  // syncPromptMinutesIdx indexes this table; e.g. index 0 = prompt after 3 min of reading.
  static constexpr uint8_t SYNC_PROMPT_MINUTES[] = {3, 5, 10, 15, 20, 25, 30};

  // Callback to resolve SD card font IDs. Set by SdCardFontSystem::begin().
  // Returns font ID or 0 if not found.
  using SdFontIdResolver = int (*)(void* ctx, const char* familyName, uint8_t fontSize);
  SdFontIdResolver sdFontIdResolver = nullptr;
  void* sdFontResolverCtx = nullptr;

  uint16_t getPowerButtonDuration() const {
    if (shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP) return 10;
    // EEGO A4: the hold must last 400 ms longer, as on stock.
    return BoardConfig::isEegoA4() ? 800 : 400;
  }
  int getReaderFontId() const;
  // Reader font point size, honoring the per-book override when active.
  uint8_t getReaderFontSize() const;
  // SD-card font family name honoring the per-book override when active (empty
  // string means "use a built-in font"). Returned pointer is owned by settings.
  const char* getReaderSdFontFamilyName() const;
  // otherDict: the entry on screen comes from the other-language dictionary of a zh/ja book,
  // whose otherDict* style (book, then global) wins over the main dictionary style.
  int getDefinitionFontId(bool otherDict = false) const;
  // Point size the definition viewer asks for: the book's dictFontPointSize when set, else
  // dictionaryFontPointSize, clamped to its range.
  // Used by the dictionary to make an SD family resident at that size (the font id
  // resolver cannot load anything itself — see getDefinitionFontId()).
  uint8_t getDefinitionPointSize(bool otherDict = false) const;
  float getDefinitionLineCompression(bool otherDict = false) const;
  // Gap before a definition paragraph, in quarter lines.
  uint8_t getDefinitionParagraphQuarters(bool otherDict = false) const;
  // Flashcard face style: the Cards values, falling back to the main dictionary style.
  // The card style fields as the open book resolves them (its override, else the global).
  uint8_t effectiveCardFontPointSize() const;
  uint8_t effectiveCardLineSpacingIdx() const;
  uint8_t effectiveCardCharSpacingIdx() const;
  uint8_t effectiveCardOtherFontPointSize() const;
  uint8_t getCardStyle() const;
  uint8_t getCardPointSize() const;
  float getCardLineCompression() const;
  int8_t getCardCharacterSpacing() const;
  // The book's family (reader font, per-book override included) at the card point size. Look-up
  // only, like getDefinitionFontId.
  int getCardFontId() const;
  // The definition family (getDefinitionFontId's rule) at `pointSize`.
  int definitionFontIdAt(uint8_t pointSize) const;

  // Pinned-font set helpers (see pinnedFonts). `key` is "@b<index>" / "@s<name>".
  bool isFontPinned(const char* key) const;
  // Add/remove `key` from the pinned set in place. Caller persists via saveToFile().
  // No-op if already in the desired state or (on add) the buffer is full.
  void setFontPinned(const char* key, bool pinned);
  int getLookupHistoryCapValue() const { return lookupHistoryCap; }
  bool isLookupHistoryUnlimited() const { return lookupHistoryCap >= HIST_CAP_UNLIMITED; }

  // Drop the SD font selection and fall back to the built-in family. The reader
  // point size comes back into BUILTIN_READER_POINT_SIZES with it, since that is
  // the only set a built-in family ships — otherwise the settings UI would keep
  // offering a size nothing renders at. Both fields are persisted in one write.
  void clearSdFontFamily();

  // Per-book override control.
  void setReaderOverride(const ReaderOverride& ov);
  void clearReaderOverride();
  const ReaderOverride& getReaderOverride() const { return readerOverride; }

  // Per-book aware reader accessors.
  // When an override is active these return override values; otherwise globals.
  uint8_t getReaderParagraphAlignment() const;
  uint8_t getReaderHyphenationEnabled() const;
  uint8_t getReaderParagraphSpacing() const;
  uint8_t getReaderParagraphIndent() const;
  uint8_t getReaderWordSpacing() const;
  // Stored 0..7 as signed -2..+5 px of tracking.
  int8_t getReaderCharacterSpacing() const;
  // Extra px between glyphs on the definition page and gloss box (-2..+5): the book's
  // dictCharacterSpacing when set, else dictCharacterSpacing.
  int8_t getDefinitionCharacterSpacing(bool otherDict = false) const;
  int8_t getReaderTextWeight() const;
  uint8_t getReaderEmbeddedStyle() const;
  // PUBLISHER_FONTS; always OFF on builds without vector fonts.
  uint8_t getReaderPublisherFonts() const;
  uint8_t getReaderTextAntiAliasing() const;
  uint8_t getReaderFocusReading() const;
  uint8_t getReaderInlineGloss() const;
  // The layout configuration the section cache is keyed on, with every per-book
  // override already resolved. The viewport is the caller's because it is the one
  // field the store cannot know.
  ReaderRenderSpec readerRenderSpec(uint16_t viewportWidth, uint16_t viewportHeight) const;
  // True when the active book asked for the word-select axis swap. Off whenever no
  // override is active (non-reader screens, XTC), since the field is per-book only.
  bool getReaderSwapWordSelectAxes() const;

  // PersistableStore hooks (getInstance/loadFromFile come from the CRTP base).
  static const char* getFilePath() { return "/.crosspoint/settings.json"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);
  // Shadows PersistableStore::saveToFile() to apply the SD-debug logging toggle
  // live on every persist before delegating to the base save.
  bool saveToFile() const;

  static void validateFrontButtonMapping(CrossPointSettings& settings);
  static uint8_t sleepTimeoutEnumToMinutes(uint8_t legacyValue);

 private:
  // In-memory per-book override. Never persisted to settings.json.
  ReaderOverride readerOverride;

 public:
  // Shared computation helpers used by both global and override code paths.
  static float lineSpacingMultiplier(uint8_t lineSpacing);

  // Pure helper: built-in family + size enum -> fontId. Public so the font
  // picker can resolve a preview fontId without mutating the active setting.
  static int computeBuiltinFontId(uint8_t family, uint8_t size);
  float getReaderLineCompression() const;
  uint8_t getReaderScreenMargin() const;    // left and right
  uint8_t getReaderVerticalMargin() const;  // top and bottom
  unsigned long getSleepTimeoutMs() const;
  int getRefreshFrequency() const;
  // Pages between maintenance refreshes in night mode, or 0 for "follow
  // getRefreshFrequency()".
  int getNightRefreshFrequency() const;
  // The frequency a reader should actually count down from: getRefreshFrequency(), or the
  // night-mode override in its place. Night-mode FAST under-develops black (see the
  // screen-entry scrub), and a reading session is repaints WITHIN one screen, which stay
  // FAST -- so the periodic maintenance page is the only thing that ever drives those
  // pixels again. "Never" is left alone in both modes: it is an explicit choice.
  int getEffectiveRefreshFrequency() const;
  // Whether a screen change should be scrubbed right now, per screenChangeClean and night mode.
  bool cleanOnScreenChange() const {
    return screenChangeClean == SCREEN_CLEAN_ALWAYS || (screenChangeClean == SCREEN_CLEAN_NIGHT && screenInverted);
  }
  // Word-select repaints between scrubs; 0 = never.
  uint8_t wordSelectCleanEvery() const {
    static constexpr uint8_t kEvery[WORD_SELECT_CLEAN_COUNT] = {5, 8, 15, 30, 0};
    return wordSelectClean < WORD_SELECT_CLEAN_COUNT ? kEvery[wordSelectClean] : 30;
  }
};

// Helper macro to access settings
#define SETTINGS CrossPointSettings::getInstance()
