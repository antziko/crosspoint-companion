#include "EpubReaderTranslationActivity.h"

#include <ArduinoJson.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalStorage.h>
#include <I18n.h>
#include <InflateReader.h>
#include <Logging.h>
#include <SdSystemDir.h>
#include <SecureHttpClient.h>
#include <WiFi.h>
#include <esp_crt_bundle.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "ReaderUtils.h"
#include "SilentRestart.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ClockSyncPolicy.h"
#include "util/PageTranslationFormat.h"
#include "util/TranslationTarget.h"

// crosspoint: every log line of this screen also goes to the SD debug log; a device in the field
// has no serial, and a failed translation is otherwise invisible.
#include <SdDebugLog.h>
#undef LOG_DBG
#undef LOG_INF
#undef LOG_ERR
#define LOG_DBG(origin, ...) SdDebugLog::log(origin, __VA_ARGS__)
#define LOG_INF(origin, ...) SdDebugLog::log(origin, __VA_ARGS__)
#define LOG_ERR(origin, ...) SdDebugLog::log(origin, __VA_ARGS__)

namespace {

constexpr int HTTP_BUF_SIZE = 2048;
// wolfSSL, not mbedTLS: this request used to go through esp_http_client (the project's only
// mbedTLS user), whose 16KB-per-direction record buffers are baked into the prebuilt framework
// and needed ~55KB contiguous -- measured on an X4, a handshake at 53236 bytes failed with
// ESP_ERR_HTTP_CONNECT after driving free heap to 356 bytes, so every translation from a
// reading session paid a silent restart. SecureHttpClient runs wolfSSL, which is built from
// source with our own user_settings.h (scripts/patch_wolfssl.py) and whose largest single
// allocation is the ~17KB record buffer. Floors adopted from KOReaderSyncClient, which ported
// the same way and measured handshakes succeeding inside a 43KB largest block.
constexpr uint32_t MIN_FREE_FOR_TLS = 35000;
constexpr uint32_t MIN_HEAP_FOR_TLS = 20000;
// What bringing up the WiFi/lwIP stack takes out of the LARGEST CONTIGUOUS block, not out of
// total free. Measured on device: 86004 at translation entry, 53236 left at the TLS gate --
// 32768 exactly. The margin on top covers association-time variation; too generous a value
// here costs a restart that wasn't needed, too tight costs the doubled WiFi+NTP this check
// exists to avoid. Used to decide BEFORE the connect whether one pass can work.
constexpr uint32_t WIFI_STACK_RESERVE = 36000;
// esp_wifi_init() (triggered by the first WiFi.mode(WIFI_STA) call) allocates its own TX/RX
// buffer pools, NVS state, and wpa_supplicant/RRM tables -- many small-to-medium allocations, not
// one big contiguous block, so this checks total free heap rather than getMaxAllocHeap(). Confirmed
// on a real device: entering Translation right after reading a memory-heavy CJK chapter (free heap
// down to ~37KB) crashed with a null-pointer fault inside wpa_supplicant's eloop_cancel_timeout --
// some internal allocation failed and the driver didn't null-check it before dereferencing. There's
// no public API to ask ESP-IDF's WiFi driver "do you have enough heap", so this margin is a
// conservative empirical floor above the crash point, not a documented ESP-IDF constant.
constexpr uint32_t MIN_HEAP_FOR_WIFI_INIT = 70000;
static std::string apiKeyPath() { return sdsystem::findUserFile("gemini.key"); }
// crosspoint: asked in order; the next one when the last was out of quota (429), busy (5xx) or
// silent past GEMINI_TIMEOUT_MS (once: a dead connection fails every model alike).
// Free-tier quotas and capacity are per model. Prices are USD millicents per million tokens for the
// footer's estimate (thinking bills as output); 0 = not known. Kept to models that answer in ~3 s.
// `thinking` is the lowest level each model is known to accept: "minimal" skips thinking, whose
// tokens otherwise eat the output budget and can leave a reply with no text.
struct GeminiModel {
  const char* name;
  uint32_t priceIn;
  uint32_t priceOut;
  const char* thinking;
};
constexpr GeminiModel GEMINI_MODELS[] = {
    {"gemini-3.1-flash-lite", 25000, 150000, "minimal"},   // $0.25 / $1.50; shuts down May 2027
    {"gemini-3.5-flash-lite", 30000, 250000, "minimal"},   // $0.30 / $2.50; 3.1's replacement
    {"gemini-3.6-flash", 75000, 375000, "minimal"},        // $0.75 / $3.75 (through 2026)
    {"gemini-3-flash-preview", 50000, 300000, "minimal"},  // $0.50 / $3.00
    {"gemini-3.8-flash", 75000, 375000, "low"},            // $0.75 / $3.75; "low" is its floor
};
// A reply takes 1-7 s; one still silent at this point is a stalled request, not a slow one.
constexpr uint32_t GEMINI_TIMEOUT_MS = 15000;
constexpr uint8_t GEMINI_MODEL_COUNT = sizeof(GEMINI_MODELS) / sizeof(GEMINI_MODELS[0]);
constexpr const char* GEMINI_MODEL = GEMINI_MODELS[0].name;
// A saved network either answers within this or is out of range; the Wi-Fi list takes over then.
constexpr unsigned long QUICK_CONNECT_TIMEOUT_MS = 12000;
// Translations are prose, and a Japanese page's is read beside Japanese: the UI face carries the
// CJK fallback.
constexpr int TRANSLATION_FONT_ID = UI_12_FONT_ID;
// crosspoint: air between lines of the translation; solid UI_12 reads cramped in the panel.
constexpr int TRANSLATION_LINE_SPACING_PERCENT = 135;

// crosspoint: the translation fills the screen: text above a divider, and two footer rows below
// it: the status and page counter, then the model and what the reply cost.
constexpr int FOOTER_GAP = 8;
constexpr int FOOTER_FONT_ID = UI_10_FONT_ID;
constexpr int FOOTER_ROWS = 2;

struct PageLayout {
  Rect body;
  int footerY;
};

// `barHeight`: what an on-screen button bar takes from the bottom.
PageLayout pageLayout(const GfxRenderer& renderer, const int barHeight) {
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  PageLayout layout;
  layout.footerY = safe.y + safe.height - barHeight - FOOTER_GAP - FOOTER_ROWS * renderer.getLineHeight(FOOTER_FONT_ID);
  // Side edges follow the Screen Margin setting, like the book page.
  const int margin = UITheme::getInstance().getMetrics().contentSidePadding;
  const int top = safe.y + margin;
  layout.body = Rect(safe.x + margin, top, std::max(0, safe.width - 2 * margin),
                     std::max(0, layout.footerY - 2 * FOOTER_GAP - top));
  return layout;
}

}  // namespace

EpubReaderTranslationActivity::EpubReaderTranslationActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                             std::string sourceText, std::string preTranslatedText,
                                                             const bool resumedAfterRestart, const StrId title,
                                                             PageTranslationAnchor anchor, const bool savedPartial,
                                                             const SavedTranslationInfo savedInfo)
    : Activity("Translation", renderer, mappedInput),
      sourceText(std::move(sourceText)),
      resumedAfterRestart(resumedAfterRestart),
      title(title),
      anchor(std::move(anchor)),
      savedPartial(savedPartial),
      savedInfo(savedInfo) {
  if (!preTranslatedText.empty()) {
    translatedText = std::move(preTranslatedText);
    hasPreTranslation = true;
    state = SHOWING_RESULT;
  }
}

bool EpubReaderTranslationActivity::stashAndRestart() {
  HalFile stash;
  if (!Storage.openFileForWrite("XLAT", translateStashPath().c_str(), stash)) {
    LOG_ERR("XLAT", "Could not write translation stash; showing low-memory error instead");
    return false;
  }
  // crosspoint: the anchor rides in the first line so the translation is still saved.
  std::string anchorLine;
  if (anchor.valid()) anchorLine = anchor.toStashLine() + "\n";
  const size_t written = stash.write(reinterpret_cast<const uint8_t*>(anchorLine.data()), anchorLine.size()) +
                         stash.write(reinterpret_cast<const uint8_t*>(sourceText.data()), sourceText.size());
  stash.close();
  if (written != anchorLine.size() + sourceText.size()) {
    LOG_ERR("XLAT", "Short write on translation stash (%u/%u); showing low-memory error instead",
            static_cast<unsigned>(written), static_cast<unsigned>(sourceText.size()));
    Storage.remove(translateStashPath().c_str());
    return false;
  }
  LOG_DBG("XLAT", "Stashed %u bytes; restarting for a fresh heap", static_cast<unsigned>(sourceText.size()));
  silentRestartToTranslation();  // does not return
  return true;
}

void EpubReaderTranslationActivity::onEnter() {
  actionBar_.layout(renderer, mappedInput.hasTouch(), UI_10_FONT_ID, 1);  // crosspoint
  Activity::onEnter();

  if (hasPreTranslation) {
    const auto body = pageLayout(renderer, barReserve(showingSaved())).body;  // crosspoint
    textPages.setLineSpacingPercent(TRANSLATION_LINE_SPACING_PERCENT);
    textPages.layout(renderer, TRANSLATION_FONT_ID, translatedText, body.width, body.height);
    requestUpdate();
    return;
  }

  // The reader activity underneath is only paused, not destroyed, so its font decompressor's
  // hot-group buffer (up to tens of KB, see FontDecompressor.cpp) is still resident and dead
  // weight here -- free it before WiFi init needs the headroom, same rationale as the identical
  // call before a chapter build in EpubReaderActivity.
  if (auto* fcm = renderer.getFontCacheManager()) {
    fcm->releaseAllFontMemory();
  }
  // crosspoint: the 32KB inflate window goes before the radio, as in KOReaderSyncActivity.
  // The reader re-reserves it if this returns without the exit restart.
  InflateReader::releaseWindow();

  const uint32_t freeHeap = ESP.getFreeHeap();
  const uint32_t maxAllocAtEntry = ESP.getMaxAllocHeap();
  LOG_DBG("XLAT", "Entering translation (free heap: %u, max alloc: %u)", static_cast<unsigned>(freeHeap),
          static_cast<unsigned>(maxAllocAtEntry));
  // Decide about the restart HERE, before WiFi. The old gate sat after the connect, so a heap
  // that couldn't carry TLS still paid for association and the NTP sync first (device log: 3.7s
  // + 1.2s), then restarted and paid for both a second time. Bringing WiFi up costs a
  // predictable slice of the largest block -- measured 100KB+ at entry down to 53KB at the TLS
  // gate -- so if that slice would leave us short, restarting now makes it a single payment.
  // Deliberately NOT "try TLS anyway and see": on the X3 the framebuffer is larger and the
  // margin thinner, and a handshake that runs out mid-way is a crash, not a clean error.
  const bool wontFitAfterWifi = maxAllocAtEntry < MIN_HEAP_FOR_TLS + WIFI_STACK_RESERVE;
  // With wolfSSL's much lower requirement this should now be false for any normal reading
  // session (measured entry: 86004, WiFi takes 32768, leaving 53236 against a 20000 floor) --
  // the restart becomes the exception it was meant to be rather than the rule.
  if (freeHeap < MIN_HEAP_FOR_WIFI_INIT || wontFitAfterWifi) {
    LOG_ERR("XLAT", "Heap too tight for a one-pass translation (free %u, maxAlloc %u, need %u)",
            static_cast<unsigned>(freeHeap), static_cast<unsigned>(maxAllocAtEntry),
            static_cast<unsigned>(MIN_HEAP_FOR_TLS + WIFI_STACK_RESERVE));
    // A long reading session (Word Lookup, chapter builds) can leave the heap too fragmented for
    // the WiFi/TLS stack even after everything reclaimable was freed -- but a silent restart
    // clears it completely (~110KB contiguous right after boot). Stash the text and retry once
    // on a fresh heap; only a post-restart failure is a real error worth showing.
    if (!resumedAfterRestart && stashAndRestart()) return;
    errorMessage = tr(STR_TRANSLATION_LOW_MEMORY);
    state = ERROR;
    requestUpdate();
    return;
  }

  WiFi.mode(WIFI_STA);
  if (!startQuickConnect()) startWifiSelection();
}

bool EpubReaderTranslationActivity::startQuickConnect() {
  {
    RenderLock lock(*this);  // SD access shares the SPI bus with the display
    WIFI_STORE.loadFromFile();
  }
  const std::string lastSsid = WIFI_STORE.getLastConnectedSsid();
  if (lastSsid.empty()) return false;
  const auto cred = WIFI_STORE.findCredential(lastSsid);
  if (!cred) return false;
  if (cred->password.empty()) {
    WiFi.begin(cred->ssid.c_str());
  } else {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  }
  connectStartMs = millis();
  state = CONNECTING;
  requestUpdate();
  return true;
}

void EpubReaderTranslationActivity::pollQuickConnect() {
  const wl_status_t status = WiFi.status();
  if (status == WL_CONNECTED) {
    // Same clock rule as the Wi-Fi list: any connection is a chance to correct the time, which
    // TLS certificate checks and the reading stats both depend on.
    // crosspoint: util/ClockSyncPolicy.h. The sync blocks the loop, so it reads the close input itself.
    const auto abortSync = [](void* self) {
      return static_cast<EpubReaderTranslationActivity*>(self)->closeRequestedDuringRequest();
    };
    if (clockNeedsNtpSync() && halClock.syncFromNTP(5000, nullptr, abortSync, this)) {
      noteClockSynced();
    }
    if (closeRequested) {
      cancel();
      return;
    }
    LOG_DBG("XLAT", "Saved network joined in %lums", millis() - connectStartMs);  // crosspoint
    onWifiComplete(true);
    return;
  }
  if (status == WL_CONNECT_FAILED || status == WL_NO_SSID_AVAIL ||
      millis() - connectStartMs > QUICK_CONNECT_TIMEOUT_MS) {
    LOG_DBG("XLAT", "Saved network did not answer (status %d); opening the Wi-Fi list", static_cast<int>(status));
    WiFi.disconnect(false);
    startWifiSelection();
  }
}

void EpubReaderTranslationActivity::startWifiSelection() {
  state = WIFI_SELECTION;
  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) { onWifiComplete(!result.isCancelled); });
}

void EpubReaderTranslationActivity::onExit() {
  Activity::onExit();

  if (!hasPreTranslation && WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestartToReader();
  }
}

bool EpubReaderTranslationActivity::readApiKey(std::string& keyOut) {
  // 192, not 256: the stack budget for a local is under 256 bytes (CLAUDE.md), and this is
  // still more than three times the longest key Google issues (a current AI Studio key is ~53
  // characters, the older AIza form 39).
  char buf[192];
  size_t len = Storage.readFileToBuffer(apiKeyPath().c_str(), buf, sizeof(buf));
  if (len == 0) return false;
  // readFileToBuffer stops at bufferSize-1 and reports the truncated length, so a key longer
  // than the buffer arrives silently cut in half and is rejected by the API as malformed. A
  // full buffer now means "this is not a key" rather than "here is most of one".
  if (len >= sizeof(buf) - 1) {
    LOG_ERR("XLAT", "gemini.key is %u+ bytes; that is not an API key", static_cast<unsigned>(len));
    return false;
  }

  size_t start = 0;
  // A UTF-8 BOM is what an editor on Windows writes when the file is saved as UTF-8, and the
  // documented way to install a key is to paste it into a text file. The three bytes go out in
  // front of the key, the API rejects it, and nothing on screen suggests the file is at fault.
  if (len - start >= 3 && static_cast<unsigned char>(buf[start]) == 0xEF &&
      static_cast<unsigned char>(buf[start + 1]) == 0xBB && static_cast<unsigned char>(buf[start + 2]) == 0xBF) {
    start += 3;
  }
  // Trim whitespace/newlines from BOTH ends: a leading space or newline corrupts the key exactly
  // as invisibly as a trailing one, and only the trailing end was handled.
  while (start < len && (buf[start] == '\n' || buf[start] == '\r' || buf[start] == ' ' || buf[start] == '\t')) {
    start++;
  }
  while (len > start && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
    len--;
  }
  if (len <= start) return false;

  keyOut.assign(buf + start, len - start);
  return true;
}

// What the screen says when Google refuses the request. The status alone separates the causes a
// reader can actually act on -- a rejected key, an account with no billing set up, a quota that
// has run out -- from one another and from "the network is down", which is what a single generic
// failure message left every one of them looking like. The code is appended because it is the
// one detail that makes a bug report actionable without asking for logs.
static std::string translationHttpError(const int httpCode) {
  // tr() pastes its argument into StrId::, so each case names its string directly.
  const char* base = tr(STR_TRANSLATION_FAILED);
  switch (httpCode) {
    case 400:
      base = tr(STR_TRANSLATION_KEY_REJECTED);
      break;
    case 401:
    case 403:
      base = tr(STR_TRANSLATION_ACCESS_DENIED);
      break;
    case 429:
      base = tr(STR_TRANSLATION_QUOTA);
      break;
    default:
      if (httpCode >= 500) base = tr(STR_TRANSLATION_SERVICE_DOWN);
      break;
  }
  if (httpCode < 0) base = tr(STR_TRANSLATION_NO_RESPONSE);  // crosspoint: timeout / connection lost
  std::string msg = base;
  if (httpCode > 0) {
    char code[16];
    snprintf(code, sizeof(code), " (%d)", httpCode);
    msg += code;
  }
  return msg;
}

int EpubReaderTranslationActivity::postGemini(const std::string& apiKey, const char* model, const std::string& body,
                                              std::string& response) {
  std::string url = "https://generativelanguage.googleapis.com/v1beta/models/";
  url += model;
  url += ":generateContent?key=";
  url += apiKey;
  // Only the translated text. The full reply also carries the model's thought signature and
  // usage counters -- 9 KB for a page whose translation is 600 bytes -- and the HTTP client
  // gathers the body in one growing string beside the TLS session: on the device that growth
  // ran out of contiguous heap and aborted.
  // crosspoint: + usage, and why a reply ended (MAX_TOKENS, SAFETY) when it carries no text.
  url += "&$fields=candidates.content.parts.text,candidates.finishReason,usageMetadata,modelVersion";

  freeink::SecureHttpClient http;
  http.setInsecure();                  // same as KOReaderSync: the wolfSSL transport has no CA bundle wired up
  http.setTimeout(GEMINI_TIMEOUT_MS);  // crosspoint
  if (!http.begin(url)) {
    LOG_ERR("XLAT", "Failed to open connection");
    return 0;
  }
  http.addHeader("Content-Type", "application/json");
  // Through the abort callback, so a close stops the connect, the handshake or the wait for the
  // answer, not only the reading of it.
  response.clear();
  const int httpCode = http.sendRequest(
      "POST", reinterpret_cast<const uint8_t*>(body.data()), body.size(),
      [&response](const uint8_t* data, const size_t len) {
        response.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      [this] { return closeRequestedDuringRequest(); });
  http.end();
  return httpCode;
}

bool EpubReaderTranslationActivity::alignSentences(const std::string& apiKey, const char* model, const unsigned total) {
  const size_t lineCount = page_translation::numberedLineTexts(translatedText).size();
  if (lineCount == 0 || lineCount >= total) return false;
  if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseAllFontMemory();
  if (ESP.getMaxAllocHeap() < MIN_HEAP_FOR_TLS || ESP.getFreeHeap() < MIN_FREE_FOR_TLS) {
    LOG_INF("XLAT", "Align skipped: low heap");
    return false;
  }

  // The reply is labels only, never book text, so it is not withheld as recitation.
  std::string prompt = "Source sentences, numbered in brackets:\n";
  prompt += page_translation::numberSentences(page_translation::stripRuby(sourceText), "[", "]");
  prompt += "\n\nTheir translation, line by line:\n";
  {
    unsigned k = 0;
    for (const auto line : page_translation::numberedLineTexts(translatedText)) {
      char tag[16];
      snprintf(tag, sizeof(tag), "L%u: ", ++k);
      prompt += tag;
      prompt.append(line);
      prompt += '\n';
    }
  }
  char ask[192];
  snprintf(ask, sizeof(ask),
           "\nThe translation has %u lines for %u source sentences: some lines translate consecutive source "
           "sentences together. For each line, in order, give",
           static_cast<unsigned>(lineCount), total);
  prompt += ask;
  prompt +=
      " the source sentence numbers it translates: one number like \"3\", or the first and last like \"6-7\". "
      "Match by meaning, not position: a short source sentence (an aside, an exclamation, a phrase) usually belongs "
      "to the line whose meaning contains it. Every source sentence belongs to exactly one line. Return a JSON "
      "array with one string per line.";

  JsonDocument reqDoc;
  reqDoc["contents"].to<JsonArray>().add<JsonObject>()["parts"].to<JsonArray>().add<JsonObject>()["text"] = prompt;
  prompt.clear();
  prompt.shrink_to_fit();
  auto config = reqDoc["generationConfig"].to<JsonObject>();
  // Matching by meaning needs some reasoning; the labels themselves are a few tokens.
  config["maxOutputTokens"] = 1024;
  config["thinkingConfig"].to<JsonObject>()["thinkingLevel"] = "low";
  config["responseMimeType"] = "application/json";
  auto schema = config["responseSchema"].to<JsonObject>();
  schema["type"] = "ARRAY";
  schema["items"].to<JsonObject>()["type"] = "STRING";
  schema["minItems"] = lineCount;
  schema["maxItems"] = lineCount;
  std::string body;
  serializeJson(reqDoc, body);
  reqDoc.clear();

  std::string response;
  const int httpCode = postGemini(apiKey, model, body, response);
  body.clear();
  body.shrink_to_fit();
  if (httpCode != 200) {
    LOG_INF("XLAT", "Align failed: HTTP %d", httpCode);
    return false;
  }
  JsonDocument respDoc;
  if (deserializeJson(respDoc, response)) return false;
  std::string joined;
  for (JsonVariantConst part : respDoc["candidates"][0]["content"]["parts"].as<JsonArrayConst>()) {
    if (const char* piece = part["text"]) joined += piece;
  }
  promptTokens += respDoc["usageMetadata"]["promptTokenCount"] | 0u;
  outputTokens +=
      (respDoc["usageMetadata"]["candidatesTokenCount"] | 0u) + (respDoc["usageMetadata"]["thoughtsTokenCount"] | 0u);
  std::vector<std::string> labels;
  labels.reserve(lineCount);
  const bool ok = page_translation::jsonStringArray(joined, labels) &&
                  page_translation::relabelLines(translatedText, labels, total);
  LOG_INF("XLAT", "Align %s: %s (finish=%s out=%u thoughts=%u)", ok ? "applied" : "rejected", joined.c_str(),
          respDoc["candidates"][0]["finishReason"] | "?",
          static_cast<unsigned>(respDoc["usageMetadata"]["candidatesTokenCount"] | 0u),
          static_cast<unsigned>(respDoc["usageMetadata"]["thoughtsTokenCount"] | 0u));
  return ok;
}

bool EpubReaderTranslationActivity::callGeminiApi(const std::string& apiKey, const char* model) {
  if (!model) model = GEMINI_MODEL;  // crosspoint: model chain
  lastHttpCode = 0;
  retryAsLines = false;

  // TLS/HTTP client init needs one large *contiguous* buffer (record buffers, X.509 parsing,
  // etc.), so the gate must check the largest allocatable block, not total free heap -- on a
  // fragmented heap (e.g. after CJK font/vertical-text work, which this session found leaves the
  // heap more fragmented than plain-text reading) total free can look comfortably above
  // MIN_HEAP_FOR_TLS while no single block that size actually exists, silently passing this check
  // only to fail deeper inside the TLS handshake instead of with this clear message.
  // Release the glyph caches AGAIN, right at the gate. onEnter() already did it, but the WiFi
  // selection screen and the return render in between re-warm them -- device log: 112KB free at
  // entry, 51KB largest block here, 4KB short of the threshold, so every translation paid a
  // silent restart (~10s: reboot, re-enter, reconnect WiFi) instead of just calling the API.
  // Nothing is drawn between here and the request, and the reader re-warms on its next page.
  if (auto* fcm = renderer.getFontCacheManager()) {
    fcm->releaseAllFontMemory();
  }

  // Both floors, for the two different failure modes: the record buffer needs one contiguous
  // block, the handshake's session object and cert-verify temps need total room. A wrong guess
  // fails soft -- wolfSSL returns MEMORY_E rather than aborting under -fno-exceptions.
  const uint32_t maxAllocHeap = ESP.getMaxAllocHeap();
  const uint32_t freeHeapNow = ESP.getFreeHeap();
  LOG_DBG("XLAT", "Calling Gemini (free: %u, max alloc: %u)", static_cast<unsigned>(freeHeapNow),
          static_cast<unsigned>(maxAllocHeap));
  if (maxAllocHeap < MIN_HEAP_FOR_TLS || freeHeapNow < MIN_FREE_FOR_TLS) {
    LOG_ERR("XLAT", "Insufficient heap for TLS: free %u (need %u), largest block %u (need %u)",
            static_cast<unsigned>(freeHeapNow), static_cast<unsigned>(MIN_FREE_FOR_TLS),
            static_cast<unsigned>(maxAllocHeap), static_cast<unsigned>(MIN_HEAP_FOR_TLS));
    // Retry once on a pristine post-restart heap; see onEnter() for the rationale.
    if (!resumedAfterRestart && stashAndRestart()) return false;
    errorMessage = tr(STR_TRANSLATION_LOW_MEMORY);
    return false;
  }

  JsonDocument reqDoc;
  auto contents = reqDoc["contents"].to<JsonArray>();
  auto part = contents.add<JsonObject>();
  auto parts = part["parts"].to<JsonArray>();
  auto textPart = parts.add<JsonObject>();
  // crosspoint: numbered, close-to-literal sentences. A fluent translation of a published book
  // reproduces its published English edition, which Gemini withholds as RECITATION. The source
  // comes numbered, so the saved original and its translation share the numbers.
  // A JSON array with exactly one string per numbered sentence: a well-known book is otherwise
  // rendered from its published translation, sentences merged where that edition merged them, and
  // the numbers no longer meet the original's.
  const unsigned sentenceCount =
      schemaRejected ? 0 : page_translation::countSourceSentences(page_translation::stripRuby(sourceText));
  std::string prompt = "Translate the following text to ";
  prompt += translation::targetLanguageName(SETTINGS.translationTarget);
  if (sentenceCount > 0) {
    char count[64];
    snprintf(count, sizeof(count), " sentence by sentence. It has %u numbered sentences", sentenceCount);
    prompt += count;
    prompt +=
        ", each starting with its number in brackets, like [1]. Return a JSON array of exactly that many strings: "
        "string N is the translation of sentence [N] alone, without its number. Never merge sentences, even where "
        "a published translation does; a fragment is translated as a fragment. Use your own wording, never a "
        "published translation's. Keep each close and literal to the original wording, but easy to read.\n\n";
  } else {
    prompt +=
        " sentence by sentence. Each sentence starts with its number in brackets, like [1]. Translate each one on "
        "a line of its own that starts with the number and a period, like \"1. \", without the brackets. Keep "
        "every number, once and in order; do not split, merge or skip sentences. Use your own wording, never a "
        "published translation's. Keep each close and literal to the original wording, but easy to read. Return "
        "only the translation, no commentary.\n\n";
  }
  // Furigana stay in the saved original only; the translator reads the plain text.
  prompt += page_translation::numberSentences(page_translation::stripRuby(sourceText), "[", "]");
  textPart["text"] = prompt;

  auto config = reqDoc["generationConfig"].to<JsonObject>();
  config["maxOutputTokens"] = 2048;
  // The model thinks before answering, and those tokens count against maxOutputTokens: at its
  // default level a long page could use up the budget and return no translation, or outlast the
  // timeout below. A translation needs little reasoning; "low" is the lowest level 3.8 accepts.
  // crosspoint: per model, from GEMINI_MODELS.
  const char* thinking = "low";
  for (const auto& m : GEMINI_MODELS) {
    if (strcmp(m.name, model) == 0) thinking = m.thinking;
  }
  config["thinkingConfig"].to<JsonObject>()["thinkingLevel"] = thinking;
  if (sentenceCount > 0) {
    config["responseMimeType"] = "application/json";
    auto schema = config["responseSchema"].to<JsonObject>();
    schema["type"] = "ARRAY";
    schema["items"].to<JsonObject>()["type"] = "STRING";
    schema["minItems"] = sentenceCount;
    schema["maxItems"] = sentenceCount;
  }

  std::string body;
  serializeJson(reqDoc, body);

  std::string response;
  const int httpCode = postGemini(apiKey, model, body, response);
  if (httpCode == 0) {
    errorMessage = tr(STR_TRANSLATION_FAILED);
    return false;
  }
  lastHttpCode = httpCode;  // crosspoint

  LOG_DBG("XLAT", "Gemini response: HTTP %d (%u bytes)", httpCode, static_cast<unsigned>(response.size()));
  if (httpCode == 400 && sentenceCount > 0) {
    LOG_INF("XLAT", "%s refused the JSON schema; asking for numbered lines", model);
    schemaRejected = true;
    retryAsLines = true;
    return false;
  }

  if (httpCode != 200 || response.empty()) {
    LOG_ERR("XLAT", "API call failed: http=%d", httpCode);
    errorMessage = translationHttpError(httpCode);
    return false;
  }

  JsonDocument respDoc;
  DeserializationError jsonErr = deserializeJson(respDoc, response);
  if (jsonErr) {
    LOG_ERR("XLAT", "JSON parse error: %s", jsonErr.c_str());
    errorMessage = tr(STR_TRANSLATION_FAILED);
    return false;
  }

  // crosspoint: what was asked and why the reply ended, to tell a short source from a short reply.
  {
    unsigned codepoints = 0;
    unsigned lines = sourceText.empty() ? 0 : 1;
    for (const char ch : sourceText) {
      if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) codepoints++;
      if (ch == '\n') lines++;
    }
    LOG_INF("XLAT", "Source %u bytes, %u chars, %u lines; finish=%s parts=%u out=%u thoughts=%u",
            static_cast<unsigned>(sourceText.size()), codepoints, lines, respDoc["candidates"][0]["finishReason"] | "?",
            static_cast<unsigned>(respDoc["candidates"][0]["content"]["parts"].size()),
            static_cast<unsigned>(respDoc["usageMetadata"]["candidatesTokenCount"] | 0u),
            static_cast<unsigned>(respDoc["usageMetadata"]["thoughtsTokenCount"] | 0u));
  }
  // crosspoint: a reply can arrive split over several parts; the translation is all of them.
  std::string joined;
  for (JsonVariantConst part : respDoc["candidates"][0]["content"]["parts"].as<JsonArrayConst>()) {
    if (const char* piece = part["text"]) joined += piece;
  }
  const char* text = joined.empty() ? nullptr : joined.c_str();
  if (!text) {
    // crosspoint: name why the reply came back empty instead of a bare "failed".
    const char* finish = respDoc["candidates"][0]["finishReason"] | "?";
    LOG_ERR("XLAT", "No text in Gemini response (finish=%s)", finish);
    if (strcmp(finish, "RECITATION") == 0 && sentenceCount > 0) {
      // One string per sentence pins the reply to the published edition's wording; free lines
      // let the model rephrase (at the cost of the odd merged sentence).
      LOG_INF("XLAT", "JSON reply withheld as recitation; asking for numbered lines");
      schemaRejected = true;
      retryAsLines = true;
      return false;
    }
    if (strcmp(finish, "RECITATION") == 0) {
      errorMessage = tr(STR_TRANSLATION_RECITATION);
    } else if (strcmp(finish, "SAFETY") == 0 || strcmp(finish, "PROHIBITED_CONTENT") == 0 ||
               strcmp(finish, "BLOCKLIST") == 0 || strcmp(finish, "SPII") == 0) {
      errorMessage = tr(STR_TRANSLATION_BLOCKED);
    } else if (strcmp(finish, "MAX_TOKENS") == 0) {
      errorMessage = tr(STR_TRANSLATION_TOO_LONG);
    } else {
      errorMessage = std::string(tr(STR_TRANSLATION_FAILED)) + " (" + finish + ")";
    }
    return false;
  }

  translatedText = std::move(joined);
  if (sentenceCount > 0) {
    // The JSON reply, as "N. text" lines; a cut-off one keeps its finished strings. Anything else
    // stays as it came: the line reader takes it.
    std::vector<std::string> sentences;
    sentences.reserve(sentenceCount);
    if (page_translation::jsonStringArray(translatedText, sentences)) {
      LOG_INF("XLAT", "JSON reply: %u of %u sentences", static_cast<unsigned>(sentences.size()), sentenceCount);
      translatedText = page_translation::numberedLines(sentences);
    } else {
      LOG_INF("XLAT", "Reply is not a JSON array; reading it as lines");
    }
  }
  const char* finishReason = respDoc["candidates"][0]["finishReason"] | "";
  cutOff = finishReason[0] != '\0' && strcmp(finishReason, "STOP") != 0;
  errorMessage.clear();  // crosspoint: a failed first model left its message here
  // crosspoint: usage for the panel footer.
  promptTokens = respDoc["usageMetadata"]["promptTokenCount"] | 0u;
  outputTokens =
      (respDoc["usageMetadata"]["candidatesTokenCount"] | 0u) + (respDoc["usageMetadata"]["thoughtsTokenCount"] | 0u);
  snprintf(modelVersion, sizeof(modelVersion), "%s", respDoc["modelVersion"] | model);
  LOG_INF("XLAT", "Usage: model=%s in=%u out=%u", modelVersion, static_cast<unsigned>(promptTokens),
          static_cast<unsigned>(outputTokens));
  return true;
}

void EpubReaderTranslationActivity::onWifiComplete(bool success) {
  if (!success) {
    errorMessage = tr(STR_TRANSLATION_WIFI_FAILED);
    state = ERROR;
    requestUpdate();
    return;
  }

  std::string apiKey;
  if (!readApiKey(apiKey)) {
    LOG_ERR("XLAT", "No usable API key at %s", apiKeyPath().c_str());  // crosspoint
    errorMessage = tr(STR_TRANSLATION_NO_API_KEY);
    state = ERROR;
    requestUpdate();
    return;
  }

  {
    RenderLock lock(*this);
    state = TRANSLATING;
  }
  requestUpdateAndWait();

  // crosspoint: out of quota or busy -> the next model, which has its own quota and capacity.
  modelIndex = 0;
  schemaRejected = false;
  retryAsLines = false;
  bool translated = callGeminiApi(apiKey, GEMINI_MODELS[0].name);
  // Asked again as numbered lines once this call's buffers are freed: the TLS session needs the heap.
  if (!translated && retryAsLines && !closeRequested) translated = callGeminiApi(apiKey, GEMINI_MODELS[0].name);
  bool timeoutRetried = false;  // crosspoint
  while (!translated && !closeRequested && modelIndex + 1 < GEMINI_MODEL_COUNT) {
    if (lastHttpCode < 0) {
      if (timeoutRetried) break;
      timeoutRetried = true;
    } else if (lastHttpCode != 429 && lastHttpCode < 500) {
      break;
    }
    LOG_INF("XLAT", "%s answered %d; trying %s", GEMINI_MODELS[modelIndex].name, lastHttpCode,
            GEMINI_MODELS[modelIndex + 1].name);
    ++modelIndex;
    translated = callGeminiApi(apiKey, GEMINI_MODELS[modelIndex].name);
    if (!translated && retryAsLines && !closeRequested)
      translated = callGeminiApi(apiKey, GEMINI_MODELS[modelIndex].name);
  }
  LOG_DBG("XLAT", "Result ok=%d model=%u err='%s' chars=%u", translated ? 1 : 0, static_cast<unsigned>(modelIndex),
          errorMessage.c_str(), static_cast<unsigned>(translatedText.size()));  // crosspoint
  // A reply short of sentences is often the published edition's sentence breaks, not a gap.
  if (translated && !cutOff && !closeRequested) {
    translatedText = page_translation::normalizeNumbering(translatedText);
    const unsigned total = page_translation::countSourceSentences(page_translation::stripRuby(sourceText));
    if (page_translation::missingNumbers(translatedText, total) > 0) {
      alignSentences(apiKey, GEMINI_MODELS[modelIndex].name, total);
    }
  }
  if (closeRequested) {
    LOG_INF("XLAT", "Translation cancelled");
    cancel();
    return;
  }
  if (translated) {
    RenderLock lock(*this);
    // crosspoint: a cut-off reply, or one missing any sentence number, is
    // saved marked incomplete so the reader shows it needs translating again.
    translatedText = page_translation::normalizeNumbering(translatedText);
    sourceSentences = page_translation::countSourceSentences(page_translation::stripRuby(sourceText));
    const unsigned missing = page_translation::missingNumbers(translatedText, sourceSentences);
    translatedSentences = sourceSentences - missing;
    incomplete = cutOff || missing > 0;
    LOG_INF("XLAT", "Sentences %u/%u cutOff=%d incomplete=%d", translatedSentences, sourceSentences, cutOff ? 1 : 0,
            incomplete ? 1 : 0);
    anchor.range.incomplete = incomplete;
    const time_t now = time(nullptr);
    anchor.savedAt = now > 1700000000 ? static_cast<uint32_t>(now) : 0;  // 0: the clock was never set
    anchor.model = modelVersion;
    anchor.numbered = true;
    // crosspoint: saved before it is shown; Back leaves through a restart.
    if (anchor.valid() && !PageTranslationStore::save(anchor, sourceText, translatedText)) {
      LOG_ERR("XLAT", "Translation not saved");
    }
    const auto body = pageLayout(renderer, barReserve(incomplete)).body;  // crosspoint: room for Retry
    textPages.setLineSpacingPercent(TRANSLATION_LINE_SPACING_PERCENT);
    textPages.layout(renderer, TRANSLATION_FONT_ID, translatedText, body.width, body.height);
    currentPage = 0;
    state = SHOWING_RESULT;
  } else {
    RenderLock lock(*this);
    state = ERROR;
  }
  requestUpdate();
}

bool EpubReaderTranslationActivity::canRetry() const {
  return !hasPreTranslation && WiFi.getMode() != WIFI_MODE_NULL && errorMessage != tr(STR_TRANSLATION_NO_API_KEY);
}

bool EpubReaderTranslationActivity::canRetryIncomplete() const {
  return state == SHOWING_RESULT && incomplete && !hasPreTranslation && WiFi.getMode() != WIFI_MODE_NULL;
}

void EpubReaderTranslationActivity::retry() {
  LOG_DBG("XLAT", "Retry after '%s'", errorMessage.c_str());
  {
    RenderLock lock(*this);  // render() reads both
    errorMessage.clear();
  }
  if (WiFi.status() == WL_CONNECTED) {
    onWifiComplete(true);
  } else {
    WiFi.disconnect(false);
    if (!startQuickConnect()) startWifiSelection();
  }
}

const char* EpubReaderTranslationActivity::confirmLabel() const {
  if ((state == ERROR && canRetry()) || canRetryIncomplete()) return tr(STR_RETRY);
  if (showingSaved()) return tr(STR_XLAT_TRANSLATE_AGAIN);
  return "";
}

void EpubReaderTranslationActivity::confirmAction() {
  if ((state == ERROR && canRetry()) || canRetryIncomplete()) {
    retry();
    return;
  }
  if (showingSaved()) {
    // The reader translates it again, freeing the chapter first.
    LOG_DBG("XLAT", "Translate again requested");
    ActivityResult result;
    result.isCancelled = false;
    setResult(std::move(result));
    finish();
  }
}

void EpubReaderTranslationActivity::cancel() {
  LOG_DBG("XLAT", "Closed in state %d", static_cast<int>(state));  // crosspoint
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}

// The panel's close input: Back, or a tap in the middle third.
bool EpubReaderTranslationActivity::closeInput() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) return true;
  int tx = 0;
  int ty = 0;
  if (!mappedInput.wasScreenTapped(tx, ty)) return false;
  const int third = renderer.getScreenWidth() / 3;
  if (tx < third || tx >= renderer.getScreenWidth() - third) return false;
  haptic_feedback::touchAction();
  return true;
}

bool EpubReaderTranslationActivity::closeRequestedDuringRequest() {
  if (closeRequested) return true;
  // Called for every byte read: look at the input at most every 30 ms.
  const uint32_t now = millis();
  if (now - lastCloseCheckMs < 30) return false;
  lastCloseCheckMs = now;
  // The loop is blocked in the request, so read the buttons and the touch panel here.
  mappedInput.update();
  closeRequested = closeInput();
  return closeRequested;
}

void EpubReaderTranslationActivity::stepPage(const int direction) {
  if (state != SHOWING_RESULT) return;
  const int next = currentPage + direction;
  if (next < 0 || next >= textPages.pageCount()) return;
  currentPage = next;
  requestUpdate();
}

void EpubReaderTranslationActivity::loop() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    cancel();
    return;
  }
  if (state == CONNECTING) {
    if (closeInput()) {
      cancel();
      return;
    }
    pollQuickConnect();
    return;
  }

  // crosspoint: Confirm retries an error or an incomplete reply, or translates a saved page again.
  if (confirmLabel()[0] != '\0' && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    confirmAction();
    return;
  }
  // crosspoint: the on-screen buttons; a tap on them is theirs alone.
  if (barShown_) {
    if (actionBar_.poll(renderer, mappedInput) == 0) {
      confirmAction();
      return;
    }
    int bx = 0;
    int by = 0;
    if (mappedInput.wasScreenTapped(bx, by) && actionBar_.hitIndex(bx, by) >= 0) return;
  }

  // crosspoint: a tap in the middle third closes the page; the sides turn it as the reader does.
  int tx = 0;
  int ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    const int third = renderer.getScreenWidth() / 3;
    if (tx >= third && tx < renderer.getScreenWidth() - third) {
      haptic_feedback::touchAction();
      cancel();
      return;
    }
  }
  if (const int scroll = ReaderUtils::definitionScrollSwipe(mappedInput)) {
    stepPage(scroll > 0 ? 1 : -1);
    return;
  }
  const auto turn = ReaderUtils::detectTouchPageTurn(renderer, mappedInput);
  if (turn.next || turn.prev) {
    stepPage(turn.next ? 1 : -1);
    return;
  }

  buttonNavigator.onNext([this] { stepPage(1); });
  buttonNavigator.onPrevious([this] { stepPage(-1); });
}

void EpubReaderTranslationActivity::render(RenderLock&&) {
  LOG_DBG("XLAT", "Render state=%d pages=%d page=%d", static_cast<int>(state), textPages.pageCount(),
          currentPage);                  // crosspoint
  renderer.clearScreen();                // crosspoint: a full page, not a panel over the reader's page
  const char* confirm = confirmLabel();  // crosspoint
  const PageLayout page = pageLayout(renderer, barReserve(confirm[0] != '\0'));

  char counter[16] = "";
  if (state == SHOWING_RESULT && textPages.pageCount() > 1) {
    snprintf(counter, sizeof(counter), "%d/%d", currentPage + 1, textPages.pageCount());
  }
  // crosspoint: footer row 1 is the status ("Saved 2026-12-03 23:48 · Incomplete", "Complete
  // 6/6"), row 2 the model and the reply's cost ("gemini-3.8-flash · 1189 tok · ~$0.0031").
  char status[64] = "";
  char details[80] = "";
  if (showingSaved()) {
    char when[24] = "";
    if (savedInfo.savedAt != 0) {
      const time_t t = static_cast<time_t>(savedInfo.savedAt);
      tm local{};
      localtime_r(&t, &local);
      strftime(when, sizeof(when), " %Y-%m-%d %H:%M", &local);
    }
    const char* note = savedInfo.incomplete ? tr(STR_XLAT_INCOMPLETE) : savedPartial ? tr(STR_XLAT_PART_OF_PAGE) : "";
    snprintf(status, sizeof(status), "%s%s%s%s", tr(STR_XLAT_SAVED), when, note[0] ? " · " : "", note);
    snprintf(details, sizeof(details), "%s", savedInfo.model);
  } else if (!hasPreTranslation) {
    snprintf(details, sizeof(details), "Gemini");
  }
  if (state == SHOWING_RESULT && !hasPreTranslation && sourceSentences > 0) {
    snprintf(status, sizeof(status), "%s %u/%u", incomplete ? tr(STR_XLAT_INCOMPLETE) : tr(STR_XLAT_COMPLETE),
             translatedSentences, sourceSentences);
  } else if (state == SHOWING_RESULT && !hasPreTranslation && incomplete) {
    snprintf(status, sizeof(status), "%s", tr(STR_XLAT_INCOMPLETE));
  }
  if (state == SHOWING_RESULT && modelVersion[0] != '\0') {
    const GeminiModel& priced = GEMINI_MODELS[modelIndex];
    const unsigned tokens = static_cast<unsigned>(promptTokens + outputTokens);
    if (priced.priceIn == 0) {
      snprintf(details, sizeof(details), "%s · %u tok", modelVersion, tokens);
    } else {
      const uint64_t millicents = (static_cast<uint64_t>(promptTokens) * priced.priceIn +
                                   static_cast<uint64_t>(outputTokens) * priced.priceOut) /
                                  1000000;  // 1 millicent = $0.00001
      snprintf(details, sizeof(details), "%s · %u tok · ~$%u.%05u", modelVersion, tokens,
               static_cast<unsigned>(millicents / 100000), static_cast<unsigned>(millicents % 100000));
    }
  }
  const int left = page.body.x;
  const int right = page.body.x + page.body.width;
  const int rowHeight = renderer.getLineHeight(FOOTER_FONT_ID);
  renderer.drawLine(left, page.footerY - FOOTER_GAP, right, page.footerY - FOOTER_GAP, 1, true);
  int statusWidth = page.body.width;
  if (counter[0] != '\0') {
    const int counterWidth = renderer.getTextWidth(FOOTER_FONT_ID, counter);
    renderer.drawText(FOOTER_FONT_ID, right - counterWidth, page.footerY, counter);
    statusWidth -= counterWidth + FOOTER_GAP;
  }
  if (status[0] != '\0' && statusWidth > 0) {
    renderer.drawText(FOOTER_FONT_ID, left, page.footerY,
                      renderer.truncatedText(FOOTER_FONT_ID, status, statusWidth).c_str());
  }
  if (details[0] != '\0') {
    renderer.drawText(FOOTER_FONT_ID, left, page.footerY + rowHeight,
                      renderer.truncatedText(FOOTER_FONT_ID, details, page.body.width).c_str());
  }

  if (state == SHOWING_RESULT) {
    auto* fcm = renderer.getFontCacheManager();
    auto scope = fcm->createPrewarmScope();
    textPages.draw(renderer, TRANSLATION_FONT_ID, page.body.x, page.body.y, translatedText, currentPage);
    scope.endScanAndPrewarm();
    textPages.draw(renderer, TRANSLATION_FONT_ID, page.body.x, page.body.y, translatedText, currentPage);
  } else {
    const char* status = state == CONNECTING    ? tr(STR_CONNECTING_SAVED_WIFI)
                         : state == TRANSLATING ? tr(STR_TRANSLATING)
                         : state == ERROR       ? errorMessage.c_str()
                                                : "";
    // crosspoint: status and errors in the popup font, as the reader's other progress messages.
    const EpdFontFamily::Style style =
        UITheme::getInstance().getMetrics().popupTextBold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
    UITheme::drawCenteredWrappedText(renderer, page.body, uiScaleSpec().smallFontId, status, 6, true, style);
  }

  const bool paged = state == SHOWING_RESULT;
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirm, paged && currentPage > 0 ? "<" : "",
                                            paged && currentPage + 1 < textPages.pageCount() ? ">" : "");
  // crosspoint: touch boards get the Confirm action as an on-screen button.
  barLabels_[0] = confirm;
  barShown_ = confirm[0] != '\0' && actionBar_.active();
  if (barShown_) actionBar_.draw(renderer, UI_10_FONT_ID, barLabels_);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
