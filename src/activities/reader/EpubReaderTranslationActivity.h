#pragma once

#include <I18n.h>

#include <string>

#include "activities/Activity.h"
#include "activities/TouchActionBar.h"
#include "components/PanelTextPages.h"
#include "util/ButtonNavigator.h"
#include "util/PageTranslationStore.h"

// crosspoint: the page's translation on a full screen of its own; the connection, progress and any
// error are shown there too. A saved network is joined without leaving it; only picking a network
// or typing a password opens the Wi-Fi list.
class EpubReaderTranslationActivity final : public Activity {
 public:
  // preTranslatedText: if non-empty, the activity shows it directly without
  // any network call (used when a translation was already extracted offline
  // during manga conversion and stored alongside the page data).
  // resumedAfterRestart: true only when setup() re-created this activity from the
  // TRANSLATE_STASH_PATH stash after a silent restart. Gates the stash-and-restart
  // fallback to one attempt -- on a pristine post-boot heap a second gate failure
  // is a real error, not fragmentation, so it must show the message instead of
  // restart-looping.
  explicit EpubReaderTranslationActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string sourceText,
                                         std::string preTranslatedText = "", bool resumedAfterRestart = false,
                                         StrId title = StrId::STR_TRANSLATE_PAGE, PageTranslationAnchor anchor = {},
                                         bool savedPartial = false, SavedTranslationInfo savedInfo = {});

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return state == CONNECTING || state == WIFI_SELECTION || state == TRANSLATING; }

 private:
  enum State {
    CONNECTING,  // joining the last-used saved network
    WIFI_SELECTION,
    TRANSLATING,
    SHOWING_RESULT,
    ERROR,
  };

  State state = WIFI_SELECTION;
  std::string sourceText;
  std::string translatedText;
  std::string errorMessage;
  bool hasPreTranslation = false;
  bool resumedAfterRestart = false;
  StrId title;  // panel heading: the page, or a selection
  // crosspoint: where the translation is saved (invalid: not saved). With a pre-translation it
  // is a saved one being shown; Confirm then asks the reader to translate the page again.
  PageTranslationAnchor anchor;
  bool savedPartial = false;       // the saved entries cover only part of the page
  SavedTranslationInfo savedInfo;  // when, by what, and whether a saved entry was incomplete
  // crosspoint: whether the reply is the whole page. cutOff: Gemini stopped for another reason
  // than finishing; the counts compare the source's sentences with the reply's numbering.
  bool cutOff = false;
  bool incomplete = false;
  unsigned sourceSentences = 0;
  unsigned translatedSentences = 0;
  bool showingSaved() const { return hasPreTranslation && anchor.valid(); }
  // crosspoint: on touch boards, which draw no button hints, the Confirm action (Retry /
  // Translate) as an on-screen button, shown only when there is one. Back is a swipe.
  TouchActionBar actionBar_;
  bool barShown_ = false;
  const char* barLabels_[1] = {};
  int barReserve(bool wanted) const { return wanted ? actionBar_.reservedHeight() : 0; }
  const char* confirmLabel() const;
  void confirmAction();

  // Write sourceText to TRANSLATE_STASH_PATH and silent-restart into a fresh-heap
  // translation (see SilentRestart.h). Returns false if the stash could not be
  // written -- caller then falls back to the low-memory error message.
  bool stashAndRestart();

  PanelTextPages textPages;  // laid out once the translation arrives
  int currentPage = 0;
  unsigned long connectStartMs = 0;
  // crosspoint: what the reply reports it used, shown in the footer. Zero until a reply.
  uint32_t promptTokens = 0;
  uint32_t outputTokens = 0;  // the translation plus the model's thinking, both billed as output
  char modelVersion[32] = "";
  // Joins the last-used saved network without the Wi-Fi list; false when there is none.
  bool startQuickConnect();
  void pollQuickConnect();
  void startWifiSelection();
  void stepPage(int direction);
  void cancel();
  // Back or a tap in the middle third, read from the input already updated.
  bool closeInput();
  // Polled while the clock sync or a request blocks the loop: reads the input and latches a close.
  bool closeRequestedDuringRequest();
  bool closeRequested = false;
  uint32_t lastCloseCheckMs = 0;

  ButtonNavigator buttonNavigator;

  bool readApiKey(std::string& keyOut);
  // crosspoint: `model` null means the first GEMINI_MODELS entry; lastHttpCode is the reply's status (0 if none).
  bool callGeminiApi(const std::string& apiKey, const char* model = nullptr);
  // POSTs one generateContent request; the reply body goes to `response`. Returns the HTTP status,
  // or 0 when no connection opened.
  int postGemini(const std::string& apiKey, const char* model, const std::string& body, std::string& response);
  // A reply that came back with fewer lines than the source has sentences: asks which sentences
  // each line covers and relabels the lines ("6-7. "). False, text untouched, when it cannot tell.
  bool alignSentences(const std::string& apiKey, const char* model, unsigned total);
  int lastHttpCode = 0;
  uint8_t modelIndex = 0;  // the GEMINI_MODELS entry last asked
  // The JSON reply was refused (HTTP 400) or withheld as recitation: ask for numbered lines.
  bool schemaRejected = false;
  bool retryAsLines = false;  // the last call failed only for the JSON form: call again
  // crosspoint: Confirm on an error screen asks again. Only once the network was brought up: a
  // low-memory or missing-key error would fail the same way.
  bool canRetry() const;
  bool canRetryIncomplete() const;  // a shown reply was incomplete
  void retry();

  void onWifiComplete(bool success);
};
