// ─────────────────────────────────────────────────────────────────────────────
// nitro_http engine — one HTTP transfer.
//
// Owns an easy handle from setup through `CURLMSG_DONE`, and is the only place
// that knows the difference between the buffered and streamed response paths.
//
// EXACTLY-ONCE COMPLETION is the invariant that matters most: every task that
// was accepted posts precisely one message to its Dart port. Cancellation posts
// `cancelled`; engine shutdown posts `engineError`; a malformed request posts
// `badRequest`. A task that never posts would hang a Dart `Future` forever, so
// `complete()` is idempotent and asserts it fired.
//
// THREADING  Everything after `attach()` runs on the engine loop thread. The
// only exceptions are `feedUpload` / `finishUpload` / `failUpload`, which touch
// the `BodyPipe`'s own mutex from the Dart thread, and `requestCancel`, which
// only sets an atomic flag — the actual `curl_multi_remove_handle` happens on
// the loop thread via the engine inbox.
// ─────────────────────────────────────────────────────────────────────────────
#pragma once

#include <cstdlib>
#include <curl/curl.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "BodyPipe.h"
#include "CancelRegistry.h"
#include "ChunkArena.h"
#include "Common.h"
#include "ContentDecoder.h"
#include "HttpCache.h"

namespace nitrohttp {

class ClientConfig;
class CookieBridge;
class CurlEngine;

/// How the response is delivered to Dart.
enum class RespMode {
  Buffered,  ///< accumulate, post one RawResponse
  Streamed,  ///< post RawResponseHead, then emit RawChunk items
  Prefetch,  ///< populate the cache, post a RawResponse with an empty body
};

/// A request whose every byte has been copied out of Nitro's parameter arena.
/// Constructed synchronously inside `sendBuffered` / `startStreamed` /
/// `prefetch`, because that arena is released the instant the call returns.
struct PendingRequest {
  RawRequest req;               ///< owns its strings and header vector
  RequestBody body;             ///< inline body, copied or taken over
  /// A streamed body's pipe, when the producer opened a direct writer before the
  /// loop thread picked the request up. The task adopts it rather than making
  /// its own, so nothing written early is lost.
  std::shared_ptr<BodyPipe> pipe;
  RespMode mode = RespMode::Buffered;
  int64_t dartPort = 0;
  double submittedAtMs = 0;     ///< for RawTimings::queueMs
};

/// Bytes held back to be emitted as one larger chunk. One malloc'd block, so
/// a flush hands the block itself to Dart instead of copying it.
class CoalesceBuffer {
 public:
  CoalesceBuffer() = default;
  ~CoalesceBuffer() { ::free(data_); }
  CoalesceBuffer(const CoalesceBuffer&) = delete;
  CoalesceBuffer& operator=(const CoalesceBuffer&) = delete;

  bool empty() const { return size_ == 0; }
  size_t size() const { return size_; }

  /// Appends `n` bytes, sizing the block for `target`. False when out of
  /// memory.
  bool append(const uint8_t* bytes, size_t n, size_t target);

  /// Gives the block up, trimmed when it is mostly unused.
  Blob take();

 private:
  uint8_t* data_ = nullptr;
  size_t size_ = 0;
  size_t capacity_ = 0;
};

class RequestTask {
 public:
  RequestTask(CurlEngine& engine, PendingRequest pending);
  ~RequestTask();

  RequestTask(const RequestTask&) = delete;
  RequestTask& operator=(const RequestTask&) = delete;

  int64_t id() const { return pending_.req.requestId; }
  RespMode mode() const { return pending_.mode; }
  CURL* easy() const { return easy_; }
  int64_t dartPort() const { return pending_.dartPort; }

  /// Hands the easy handle back to the caller, leaving this task without one.
  ///
  /// The engine calls this after `curl_multi_remove_handle` so it can recycle the
  /// handle instead of paying `curl_easy_cleanup` + `curl_easy_init` per request
  /// (see `CurlEngine::recycleEasy`). The destructor still cleans up whatever it
  /// is left holding, so forgetting to call this leaks nothing.
  ///
  /// PRECONDITION: the handle is not attached to a multi.
  [[nodiscard]] CURL* detachEasy() {
    CURL* easy = easy_;
    easy_ = nullptr;
    return easy;
  }

  /// Builds the easy handle and applies client + request options. Returns
  /// non-ok when the request cannot be attempted at all; the caller then
  /// completes with that error instead of adding the handle.
  EngineError prepare(const ClientConfig& config, CookieBridge* cookies,
                      const std::shared_ptr<HttpCache>& cache);

  /// Serves a fresh cache hit without touching the network. Returns true when it
  /// completed the task.
  ///
  /// After a 304 the caller passes `afterRevalidation = true`, which serves the
  /// stored entry whether the freshness check now calls it fresh or stale. RFC
  /// 9111 §4.3.3: a 304 updates the stored response and the request is answered
  /// with THAT. Re-running the freshness test would hand the caller a bare 304
  /// for the common `Cache-Control: max-age=0` + `ETag` pattern, where the
  /// entry's own lifetime is zero by design and the revalidation is the whole
  /// mechanism that establishes freshness.
  bool tryServeFromCache(const std::shared_ptr<HttpCache>& cache,
                         bool afterRevalidation = false);

  /// Called once from the loop thread after `curl_multi_add_handle` succeeded.
  void markAttached();
  bool attached() const { return attached_; }

  /// `CURLMSG_DONE`. Collects `CURLINFO_*`, finalises the cache write, and
  /// completes exactly once. `curlCode` is the raw `CURLcode`.
  void finish(int curlCode);

  /// Completes with an explicit error without consulting curl. Used for
  /// cancellation before attach, shutdown, and preparation failures.
  void completeWithError(const EngineError& err);

  bool completed() const { return completed_; }

  // ── Cancellation ───────────────────────────────────────────────────────────

  /// Any thread. Sets the flag that `XFERINFOFUNCTION` observes, so a transfer
  /// already inside a curl callback aborts with `CURLE_ABORTED_BY_CALLBACK`.
  void requestCancel();

  /// Any thread. True when this transfer was cancelled directly OR its token
  /// was, which is why the token is consulted here rather than being copied
  /// into `cancelled_`: one store on the shared state cancels every bound
  /// transfer at once, with no per-task bookkeeping to keep in sync.
  bool cancelRequested() const {
    return cancelled_.load(std::memory_order_acquire) ||
           (token_ != nullptr && token_->cancelled());
  }

  /// The token this transfer is bound to, or `0`. Loop thread reads it when
  /// sweeping tasks for a token-wide cancel.
  int64_t cancelTokenId() const { return pending_.req.options.cancelTokenId; }

  /// The reason recorded on the bound token, or empty. Only read when a
  /// transfer is actually being failed, so the lock it takes is off the hot path.
  std::string cancelReason() const {
    return token_ == nullptr ? std::string() : token_->reason();
  }

  // ── Idle deadline ──────────────────────────────────────────────────────────

  /// Loop thread. Milliseconds left before this transfer must be aborted for
  /// going quiet, or a negative value when no deadline is armed.
  ///
  /// curl cannot police this for us: `CURLOPT_LOW_SPEED_*` compares an AVERAGE
  /// rate over a rolling window, so a body that delivers a 16 KiB chunk and
  /// then stalls for five seconds still averages kilobytes per second and is
  /// never aborted. "No byte for N ms" needs its own clock.
  ///
  /// Unarmed before the first response header — the connect budget owns that
  /// window — and while either direction is paused for flow control, because a
  /// consumer that stopped granting credit is not a peer that went quiet.
  double idleBudgetRemainingMs(double now) const;

  /// Applies `CURLOPT_URL`, rewriting the host when an SNI override is set.
  void applyUrl(const RawRequest& req, const ClientConfig& config);

  /// Milliseconds until a part-full `coalesceBuf_` must be emitted anyway, `0`
  /// when it is already due, or `-1` when nothing is held back.
  ///
  /// The size threshold is checked as blocks arrive, which is enough for a fast
  /// body but bounds nothing on a slow one — a link that goes quiet mid-chunk
  /// stops producing the very callbacks that would notice the chunk ageing. The
  /// loop therefore polls against this instead.
  double coalesceHoldRemainingMs(double now) const;

  /// Emits the held chunk if it is due. Loop thread only.
  void flushAgedCoalesce(double now);

  /// Loop thread. Completes the task with `timeoutIdle`; the caller retires it.
  void completeWithIdleTimeout();

  // ── Download flow control (streamed mode) ─────────────────────────────────

  /// Loop thread. Adds credit and releases acked payloads. Returns true when
  /// the transfer was paused and should now be unpaused.
  bool grantCredit(int64_t chunkCount, int64_t ackedChunks);
  bool writePaused() const { return writePaused_; }
  void clearWritePause() { writePaused_ = false; }

  // ── Upload flow control (streamed request bodies) ─────────────────────────

  /// Dart thread. Returns bytes currently buffered.
  int64_t feedUpload(const uint8_t* data, size_t n);
  void finishUpload();
  void failUpload(const std::string& message);
  bool readPaused() const { return readPaused_; }
  void clearReadPause() { readPaused_ = false; }
  bool hasUploadPipe() const { return pipe_ != nullptr; }
  /// Shared so a direct writer can outlive the task — see `CurlEngine::uploadWrite`.
  const std::shared_ptr<BodyPipe>& uploadPipe() const { return pipe_; }
  int64_t uploadContentLength() const {
    return pending_.req.options.uploadContentLength;
  }

 private:
  // curl callback trampolines
  static size_t onHeader(char* buf, size_t size, size_t n, void* self);
  static size_t onWrite(char* buf, size_t size, size_t n, void* self);
  static size_t onRead(char* buf, size_t size, size_t n, void* self);
  static int onProgress(void* self, curl_off_t dlTotal, curl_off_t dlNow,
                        curl_off_t ulTotal, curl_off_t ulNow);

  size_t handleHeader(const char* data, size_t len);
  size_t handleWrite(const char* data, size_t len);
  size_t handleRead(char* dst, size_t capacity);

  /// First thing `emitHeadIfNeeded` does, because both the cache write-back and
  /// the published head read `headers_` after it has run.
  void beginContentDecoding();
  /// Completes the task with `responseTooLarge`, naming the ceiling.
  ///
  /// [curlCode] distinguishes the two checks: `CURLE_FILESIZE_EXCEEDED` when a
  /// declared `Content-Length` was refused before the body was read, `0` when
  /// the running count caught a body that was chunked or under-declared.
  void failResponseTooLarge(int64_t limit, int curlCode = 0);

  /// Completes the task with `decompressionFailure` and the decoder's message.
  void failContentDecoding();

  void emitHeadIfNeeded();
  void emitChunk(const uint8_t* data, size_t len);
  /// As `emitChunk`, for a block the task already owns.
  void emitPayload(Blob payload);

  /// Emits whatever `coalesceBuf_` is holding, if anything, and spends a credit.
  ///
  /// Must run before anything that ends or suspends the flow of body bytes —
  /// the terminal chunk, a pause, a failure — or the tail of the body would be
  /// delivered late or not at all.
  void flushCoalesced();
  /// Delivers a finished BUFFERED response with one post. nitro's
  /// `NitroCompletionBatch` coalesces these at the bridge when a burst finishes
  /// while Dart is busy, so a burst still costs one isolate wake without any
  /// batching here. Takes ownership of `blob`.
  void deliverBuffered(Blob blob);
  /// Encodes and posts a buffered response, moving a large body to Dart
  /// zero-copy. May move `response.body` out.
  void deliverResponse(RawResponse& response);

  void emitTerminalChunk(const EngineError& err);
  void emitProgress(RawEventKind kind, int64_t now, int64_t total);
  void collectTimings(RawTimings* out);
  void collectTransferInfo();

  CurlEngine& engine_;
  PendingRequest pending_;
  CURL* easy_ = nullptr;
  struct curl_slist* headerList_ = nullptr;
  /// Owned `CURLOPT_CONNECT_TO` entry for an SNI override. curl does not copy
  /// the list, so it has to outlive the transfer.
  struct curl_slist* connectToList_ = nullptr;
  FILE* uploadFile_ = nullptr;

  // Set when the request names a `responseFilePath`: the body is written here
  // instead of into `bodyBuf_`, so a multi-gigabyte download never sits in
  // memory on either side of the bridge.
  FILE* responseFile_ = nullptr;

  bool attached_ = false;
  // Header accumulation. A redirect chain restarts the block, so the vectors
  // are cleared whenever a new status line arrives.
  std::vector<RawHeader> headers_;
  int64_t statusCode_ = 0;
  std::string reasonPhrase_;
  bool headSent_ = false;

  std::vector<uint8_t> bodyBuf_;   // buffered + prefetch modes

  // Decoded body bytes delivered so far, checked against `maxResponseBytes_`.
  // Counted after decoding because that is the size the caller would actually
  // receive.
  int64_t bodyBytes_ = 0;

  // Copied from the client config at `prepare`: the write callback runs on the
  // loop thread long after that reference has gone out of scope.
  int64_t maxResponseBytes_ = 0;
  size_t readOffset_ = 0;          // inline-body upload cursor

  // Content decoding. Null means "pass the body through untouched", which is
  // what an absent, `identity` or unrecognised `Content-Encoding` gets.
  std::unique_ptr<ContentDecoder> decoder_;
  bool decodedBody_ = false;
  std::vector<uint8_t> decodeBuf_;  // reused per write, so a streamed body does
                                    // not allocate once per socket read

  // Streamed download bookkeeping.
  ChunkArena arena_;
  int64_t emittedSeq_ = 0;
  int64_t credits_ = 0;
  bool writePaused_ = false;

  /// Bytes held back to be emitted as one larger chunk. See `coalesceTarget_`.
  CoalesceBuffer coalesceBuf_;

  /// Chunk size this transfer batches up to, or 0 to emit as bytes arrive.
  ///
  /// Decided once from `Content-Length` and the client's `streamChunkBytes`, in
  /// `emitHeadIfNeeded`, because it needs the final headers and must not change
  /// mid-body. A 32 MiB body arrives as ~2050 calls to the write callback since
  /// curl's buffer is 16 KiB, and each emit costs a chunk struct, a zero-copy
  /// proxy with a finalizer, a credit, and a `controller.add` on the Dart side —
  /// measured at 4.81 us per chunk, 9.9 ms over the transfer, 7.4 % on top of a
  /// download whose buffered equivalent takes 134 ms.
  ///
  /// Zero for anything short, of unknown length, or content-decoded, so a
  /// trickling response — server-sent events, a long poll — never has a byte
  /// held waiting for more that may be seconds away.
  ///
  /// Raising `CURLOPT_BUFFERSIZE` instead was tried and lost (see
  /// `ClientConfig.cpp`): it enlarges curl's socket reads and forces the credit
  /// window down to keep in-flight memory constant. Coalescing here changes
  /// neither — curl still reads 16 KiB at a time, and credits still bound how
  /// much is outstanding.
  size_t coalesceTarget_ = 0;
  /// The client's coalescing settings as they stood when this request started.
  int64_t streamChunkBytes_ = -1;
  /// Whether the client remembers Strict-Transport-Security; see
  /// `collectTransferInfo`.
  bool hstsEnabled_ = false;
  /// Whether `applyUrl` gave curl a different URL than the request's.
  bool urlRewritten_ = false;
  int64_t streamChunkMinContentLength_ = -1;
  int64_t streamChunkMaxHoldMs_ = -1;

  /// Longest `coalesceBuf_` may be held before it is emitted part-full.
  double coalesceMaxHoldMs_ = 0.0;

  /// When the current batch took its first byte, for the age check.
  double coalesceStartedMs_ = 0.0;

  // Streamed upload bookkeeping.
  std::shared_ptr<BodyPipe> pipe_;
  bool readPaused_ = false;

  // Progress throttling — one event per 100 ms at most, plus a synthesized
  // terminal event from the completion path so callers always see 100 %.
  double lastProgressMs_ = 0;
  int64_t lastDlNow_ = 0;
  int64_t lastUlNow_ = 0;

  // Idle deadline. `lastActivityMs_` is 0 while the clock is unarmed.
  int64_t idleTimeoutMs_ = 0;
  double lastActivityMs_ = 0;

  // Cache.
  std::string cacheKey_;
  std::unique_ptr<CacheWriter> cacheWriter_;
  std::shared_ptr<HttpCache> cache_;
  bool revalidating_ = false;
  bool servedFromCache_ = false;

  // Completion.
  std::atomic<bool> cancelled_{false};

  /// Shared with every other transfer bound to the same token, and with the
  /// registry. Held by `shared_ptr` so a `releaseCancelToken` mid-transfer drops
  /// only the registry's reference and can never dangle this one. Null when the
  /// request carries no token, which is the common case.
  std::shared_ptr<CancelState> token_;
  bool completed_ = false;
  double startedAtMs_ = 0;

  // Transfer info copied out of curl BEFORE `curl_easy_cleanup`, because
  // `CURLINFO_*` strings are owned by the handle.
  std::string finalUrl_;
  std::string primaryIp_;
  int64_t primaryPort_ = 0;
  int64_t redirectCount_ = 0;
  RawHttpVersion version_ = NITRO_NITRO_HTTP_RAWHTTPVERSION_UNKNOWN;
  int64_t contentLength_ = -1;
  RawTimings timings_{};
};

}  // namespace nitrohttp
