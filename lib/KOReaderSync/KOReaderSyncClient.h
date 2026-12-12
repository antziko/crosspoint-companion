#pragma once

#ifdef BOARD_HAS_PSRAM
#include <HalMemory.h>
#endif
#include <cstdint>
#include <optional>
#include <string>

/**
 * Optional document metadata sent alongside progress sync requests.
 * Mirrors the metadata object added in KOReader PR #15306.
 * The official sync server ignores this field; custom servers may use it.
 */
struct KOReaderMetadata {
  std::string filename;  // e.g. "my_book.epub"
  std::string title;     // Document title from EPUB metadata
  std::string authors;   // Author(s) from EPUB metadata
  // Raw JSON of the book's plugin sidecar ("<book>.meta.json"): e.g. a
  // service book id a plugin recorded at download time, so a custom sync
  // server can route progress to that service. Its flat fields are sent
  // verbatim (JSON types kept) inside the metadata object; the firmware
  // assigns no meaning to the keys. Empty for books without a sidecar.
  std::string extraJson;
};

/**
 * Rich CrossPoint position sent alongside progress uploads. Maps 1:1 onto the
 * crosspoint-sync extended `position` object (see crosspoint-sync docs/API.md).
 * Exchanged only with a crosspoint-sync server, which stores them; third-party
 * kosync servers neither receive nor are trusted to supply them. These fields
 * are layout-dependent compatibility hints only — the standard XPath is the
 * content anchor.
 */
struct KOReaderRichPosition {
  uint32_t pctQ = 0;                       // Percentage quantized 0..1,000,000 (metadata/fallback)
  uint16_t spineIndex = 0;                 // Spine (chapter) index
  uint16_t pageNumber = 0;                 // Page within spine (layout-dependent hint)
  uint16_t totalPages = 1;                 // Spine page count (layout-dependent hint)
  std::optional<uint16_t> paragraphIndex;  // Synthetic 1-based paragraph index
  std::string xpath;                       // KOReader-style xpath (server cap: 120 bytes)
};

/**
 * Progress data from KOReader sync server.
 */
struct KOReaderProgress {
  std::string document;                          // Document hash
  std::string progress;                          // XPath-like progress string
  float percentage;                              // Progress percentage (0.0 to 1.0)
  std::string device;                            // Device name
  std::string deviceId;                          // Device ID
  int64_t timestamp;                             // Unix timestamp of last update
  std::optional<KOReaderMetadata> metadata;      // Optional document metadata
  std::optional<KOReaderRichPosition> position;  // Optional rich position (crosspoint-sync servers only)
  bool metadataWanted = false;                   // GET only: crosspoint-sync has no title for this document
};

/**
 * One device's reading-stats entry for a document (self-hosted server extension).
 * The server stores one opaque JSON blob per device id; this is the parsed form.
 * Counters are per-device and monotonic — the merged total for display is the sum
 * across devices, never stored back into any single device's counter.
 */
struct KOReaderStatsEntry {
  char deviceId[24] = {0};        // Hash field name on the server
  uint32_t seconds = 0;           // "s": that device's lifetime reading seconds for the book
  uint32_t lastReadDayIndex = 0;  // "lr": days-since-2000 of last dated session (0 = none)
  uint8_t lastReadHour = 0;       // "lh"
  uint8_t lastReadMinute = 0;     // "lm"
};

/**
 * A quote highlight's identity on the wire: the bookmark blob's (s, sw, ew).
 * A crosspoint-sync server lists the quotes whose full text it still lacks
 * (the blob carries only a snippet) in its bookmark PUT response.
 */
struct KOReaderQuoteKey {
  uint16_t spine = 0;
  uint16_t startWord = 0;
  uint16_t endWord = 0;
};

/** Full text for one quote, answering a KOReaderQuoteKey request. */
struct KOReaderQuoteText {
  KOReaderQuoteKey key;
  std::string text;
};

/**
 * Optional fold callback for the cross-device dated reading-history merge.
 *
 * When passed to getStats(), it is invoked once per OTHER device whose stats
 * entry carries a dated-history section ("h"). `blob`/`len` are the
 * base64-DECODED bytes (a ReadingTimeHistory blob); the caller deserializes and
 * folds them into its own accumulator. Kept as a plain fn pointer + ctx (no
 * std::function — avoids heap/closure overhead) so this lib stays free of any
 * src/ ReadingTimeHistory dependency.
 */
struct StatsDatedFold {
  void* ctx = nullptr;
  void (*fn)(void* ctx, const uint8_t* blob, size_t len) = nullptr;
};

/**
 * HTTP client for KOReader sync API.
 *
 * Base URL: https://sync.koreader.rocks:443/
 *
 * API Endpoints:
 *   GET /users/auth - Authenticate (validate credentials)
 *   GET /syncs/progress/:document - Get progress for a document
 *   PUT /syncs/progress - Update progress for a document
 *   GET /syncs/bookmarks/:document - Get bookmarks for a document (self-hosted server extension)
 *   PUT /syncs/bookmarks - Update bookmarks for a document (self-hosted server extension)
 *   PUT /syncs/bookmarks/text - Full quote text a bookmark PUT asked for (crosspoint-sync)
 *
 * Authentication:
 *   x-auth-user: username
 *   x-auth-key: MD5 hash of password
 */
class KOReaderSyncClient {
 public:
  enum Error {
    OK = 0,
    NO_CREDENTIALS,
    NETWORK_ERROR,
    AUTH_FAILED,
    SERVER_ERROR,
    JSON_ERROR,
    NOT_FOUND,
    LOW_MEMORY,
    USER_EXISTS
  };

  /**
   * RAII guard for a keep-alive connection session.
   *
   * While an instance is alive, every sync request reuses ONE keep-alive TLS
   * connection (a single handshake) instead of opening a fresh connection per
   * leg. This avoids the ESP32-C3 LWIP TIME_WAIT / socket churn that makes rapid
   * back-to-back reconnects (e.g. a PUT immediately after a GET) fail with
   * sock<0 and ~16s connect timeouts. Construct one around a full sync sequence;
   * the underlying connection is closed when the guard is destroyed.
   */
  class SyncSession {
   public:
    SyncSession();
    ~SyncSession();
    SyncSession(const SyncSession&) = delete;
    SyncSession& operator=(const SyncSession&) = delete;
  };

  /**
   * Authenticate with the sync server (validate credentials).
   * @return OK on success, error code on failure
   */
  static Error authenticate();

  /**
   * Register a new account on the sync server (KOSync /users/create).
   * Uses the configured username + MD5 password.
   * @return OK on success, USER_EXISTS if the username is taken, error code otherwise
   */
  static Error createUser();

  /**
   * Get reading progress for a document.
   * @param documentHash The document hash (from KOReaderDocumentId)
   * @param outProgress Output: the progress data
   * @return OK on success, NOT_FOUND if no progress exists, error code on failure
   */
  static Error getProgress(const std::string& documentHash, KOReaderProgress& outProgress);

  /**
   * Update reading progress for a document.
   * @param progress The progress data to upload
   * @return OK on success, error code on failure
   */
  static Error updateProgress(const KOReaderProgress& progress);

  /**
   * Get the bookmarks blob for a document (self-hosted server extension).
   *
   * The server stores bookmarks as an opaque pre-serialized JSON-array string;
   * this returns that string verbatim for the caller to parse.
   *
   * @param documentHash The document hash (must match the progress hash for the book)
   * @param outBookmarksJson Output: the JSON-array string (empty if server stored none)
   * @return OK on success, NOT_FOUND if no bookmarks exist, error code on failure
   */
  static Error getBookmarks(const std::string& documentHash, std::string& outBookmarksJson);

  /**
   * Replace the bookmarks blob for a document (self-hosted server extension).
   * @param documentHash The document hash
   * @param bookmarksJson Pre-serialized JSON-array string of all bookmarks
   * @param needText Optional array of MAX_QUOTE_TEXT_REQUESTS entries, filled from the
   *   response's "need_text" list (quotes the server wants full text for)
   * @param needCount Output: entries filled in needText (0 when the server sent none)
   * @return OK on success, error code on failure
   */
  static Error updateBookmarks(const std::string& documentHash, const std::string& bookmarksJson,
                               KOReaderQuoteKey* needText = nullptr, size_t* needCount = nullptr);

  /** Most quote-text requests read from one bookmark PUT response. */
  static constexpr size_t MAX_QUOTE_TEXT_REQUESTS = 8;

  /**
   * Send full quote text the server asked for in a bookmark PUT response.
   * @param documentHash The document hash
   * @param items The quotes and their text
   * @param count Entries in items
   * @return OK on success, error code on failure
   */
  static Error updateQuoteTexts(const std::string& documentHash, const KOReaderQuoteText* items, size_t count);

  /** Max device entries parsed from a stats response; extras are dropped. */
  static constexpr size_t MAX_STATS_DEVICES = 8;

  /**
   * Get per-device reading-stats entries for a document (self-hosted server extension).
   * @param documentHash The document hash (must match the progress hash for the book)
   * @param outEntries Caller-provided array of MAX_STATS_DEVICES entries
   * @param outCount Output: number of entries filled
   * @param fold Optional dated-history fold callback. When non-null, each OTHER
   *   device's base64-decoded "h" section is passed to fold->fn for the caller to
   *   merge (cross-device dated history). Self entry and entries without "h" are
   *   skipped. Used only for the global pseudo-document.
   * @param dictFold Optional dictionary-history fold callback. Same contract as
   *   `fold` but for each OTHER device's base64-decoded "dh" section (per-book
   *   lookup-history merge). Self entry and entries without "dh" are skipped.
   * @param fcFold Optional flashcard fold callback. Same contract as `fold` but
   *   for each OTHER device's base64-decoded "fc" section (per-book flashcard
   *   deck merge). Self entry and entries without "fc" are skipped.
   * @return OK on success, NOT_FOUND if no stats exist, error code on failure
   */
  static Error getStats(const std::string& documentHash, KOReaderStatsEntry* outEntries, size_t& outCount,
                        const StatsDatedFold* fold = nullptr, const StatsDatedFold* dictFold = nullptr,
                        const StatsDatedFold* fcFold = nullptr);

  /**
   * Replace THIS device's stats blob for a document (self-hosted server extension).
   * Other devices' blobs are untouched (one hash field per device on the server).
   * @param documentHash The document hash
   * @param entry The local device's counters (deviceId field is ignored; deviceId() is sent)
   * @param dated Optional pre-serialized ReadingTimeHistory blob bytes; when non-null
   *   they are base64-encoded into an "h" field appended to the stats blob (global
   *   pseudo-document only — per-book PUTs pass nullptr and keep the small blob).
   * @param datedLen Length of `dated` in bytes (ignored when dated is null).
   * @param dict Optional per-book dictionary-history blob (LookupHistory::serializeBlob);
   *   when non-null it is base64-encoded into a "dh" field appended to the stats blob.
   * @param dictLen Length of `dict` in bytes (ignored when dict is null).
   * @param fc Optional per-book flashcard blob (FlashcardDeck::serializeForUpload);
   *   when non-null it is base64-encoded into an "fc" field appended to the stats blob.
   * @param fcLen Length of `fc` in bytes (ignored when fc is null).
   * @return OK on success, error code on failure
   */
  static Error updateStats(const std::string& documentHash, const KOReaderStatsEntry& entry,
                           const uint8_t* dated = nullptr, size_t datedLen = 0, const uint8_t* dict = nullptr,
                           size_t dictLen = 0, const uint8_t* fc = nullptr, size_t fcLen = 0);

#ifdef BOARD_HAS_PSRAM
  /** Largest whole-deck blob either direction of the fcfull channel; the server caps at the same size. */
  static constexpr size_t kFcFullMaxBytes = 4 * 1024 * 1024;

  /**
   * GET every other device's whole flashcard deck for this book (crosspoint-sync /syncs/fcfull):
   * "#<device_id>" lines, each followed by that device's FlashcardDeck::serializeFull blob. The body
   * lands in PSRAM. NOT_FOUND on a server without the route; OK with outLen 0 when none stored.
   */
  static Error getFcFull(const std::string& documentHash, HalMemory::PsramBuffer& out, size_t& outLen);

  /** PUT this device's whole flashcard deck for this book (plain text, <= kFcFullMaxBytes). */
  static Error putFcFull(const std::string& documentHash, const uint8_t* data, size_t len);
#endif

  /**
   * Unique, stable per-chip device id ("crosspoint-<efuse mac hex>") sent as
   * device_id in progress and stats uploads.
   */
  static const char* deviceId();

  /**
   * Server capability/version tag (e.g. "stats-v1") echoed by the stats-enabled
   * self-hosted server in its updateStats response. Empty string when the last
   * updateStats got no tag — i.e. a server without the stats extension.
   * Valid after the most recent updateStats() call.
   */
  static const char* statsServerTag();

  /**
   * Get human-readable error message.
   */
  static const char* errorString(Error error);

  /** HTTP status code from the last request (for diagnostics). */
  static int lastHttpCode;

  /**
   * Is the station still associated with an AP?
   *
   * A round that loses the link mid-way has nothing left to talk to: every later leg
   * fails in a few milliseconds against a dead socket, and a retry cannot recover what
   * is not a transient transport error. Callers use this to stop early instead of
   * burning legs and reporting a partial sync as a success.
   *
   * Same primitive the SD trace's `rssi=` reads (SdDebugLog::captureNetSnapshot), so a
   * capture showing `rssi=0` on a failed leg is this returning false.
   *
   * Association only — see linkOnline() for the stricter test, and for why a retry loop
   * wants this one rather than that one.
   */
  static bool linkUp();

  /**
   * Is the station associated AND holding an address?
   *
   * Association is not reachability. Auto-reconnect is on by default, so a dropped round
   * runs re-associate -> DHCP -> usable, and linkUp() turns true at the middle step — a
   * second or two before any request can succeed. A leg gated on linkUp() alone can
   * therefore run into a stack with no route and report the server as having failed.
   *
   * Use this for a ONE-SHOT leg, where a false positive is pure waste. Do NOT use it to
   * end a retry loop: the loop's settle delay is often exactly long enough for DHCP to
   * finish, so a lease that is merely late would abandon a round that was about to
   * recover. Same predicate the Wi-Fi picker and the OPDS browser use for "online".
   */
  static bool linkOnline();

  /**
   * Cumulative transfer counters for the sync summary. resetByteCounters() zeroes
   * both at the start of a sync; bytesDown() sums GET response-body bytes, bytesUp()
   * sums PUT request-body bytes, across every leg run since the reset.
   */
  static void resetByteCounters();
  static uint32_t bytesDown();
  static uint32_t bytesUp();

  // --- In-request heartbeat -------------------------------------------------
  // A sync runs INLINE on the calling activity's task (performSync() is not a
  // FreeRTOS task), so Activity::loop() cannot tick while a leg is in flight and a
  // slow leg leaves the screen frozen on one label. A device capture shows STATS_GET
  // taking 51-60s while every other leg to the same server answered in 20-73ms.
  //
  // This hands the caller the only poll point that exists inside a blocking request:
  // SecureHttpClient calls its AbortCallback on every iteration of the header/body
  // read loops, including the delay() waits. `elapsedMs` is measured from the start of
  // the current request.
  //
  // Raw function pointer + ctx, not std::function, per the project rule on template /
  // std::function bloat — this signature would otherwise be instantiated per call site.
  //
  // CONTRACT — read before implementing one:
  //  - It is called from inside the socket read loop on the sync task. Whatever it does
  //    delays the transfer, so it MUST rate-limit itself on a TIME FLOOR. Never make the
  //    work proportional to bytes: on X3 the SD shares the display SPI bus, and a
  //    byte-triggered repaint feeds back (slower transfer -> more repaints -> slower
  //    still), which is exactly how #2957 stage L took a download from 121KB/s to 5KB/s.
  //    `received`/`total` are here to be DISPLAYED on a time-driven tick, never to drive
  //    one. `total` is 0 until the Content-Length header has been parsed (and stays 0 if
  //    the server sends none), so `received` climbing with `total` still 0 is normal.
  //  - It must not allocate meaningfully: heap here is at its tightest (measured 24464
  //    free mid-STATS_GET).
  //  - Pass nullptr to clear. The client holds the pointer, so any object-bound callback
  //    MUST clear it before that object is destroyed (activities are deleted on exit).
  static void setHeartbeat(void (*fn)(void* ctx, uint32_t elapsedMs, size_t received, size_t total), void* ctx);
};
