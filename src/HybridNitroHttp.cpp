// ─────────────────────────────────────────────────────────────────────────────
// nitro_http — the bridge implementation.
//
// This file is deliberately thin. It does exactly four things:
//
//   1. Registers a typed factory so each Dart-side instance key produces its own
//      C++ object with a `RoleHandle` (`engine` / `c:<id>` / `ws:<id>`).
//   2. Installs the process-global `StreamSink`, because the generated `emit_*`
//      helpers are members of the bridge class while the port registries they
//      write to are file-level statics keyed by stream NAME. The engine must not
//      depend on the generated class, so it goes through the sink instead.
//   3. Deep-copies every parameter before returning. Nitro releases the
//      parameter arena the instant a registering call returns, so retaining a
//      `NitroCppBuffer` or a `@zeroCopy` pointer past that point reads freed
//      memory. This is the single most dangerous contract in the plugin.
//   4. Delegates.
//
// On Apple platforms SwiftPM globs `Sources/`, which
// forwards here, and the `#include` at the bottom pulls in the whole engine as
// one unity translation unit. The CMake platforms define
// NITRO_HTTP_ENGINE_SEPARATE_TUS and compile each engine source individually.
// ─────────────────────────────────────────────────────────────────────────────

#include "../lib/src/generated/cpp/nitro_http.native.g.h"

#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "engine/CancelRegistry.h"
#include "engine/Common.h"
#include "engine/CurlEngine.h"
#include "engine/DartPost.h"
#include "engine/EngineRegistry.h"
#include "engine/HttpCache.h"
#include "engine/Wire.h"
#include "engine/WsSession.h"

namespace {

using namespace nitrohttp;

class HybridNitroHttpImpl final : public HybridNitroHttpNative {
 public:
  explicit HybridNitroHttpImpl(const std::string& key)
      : role_(EngineRegistry::resolve(key)) {}

  ~HybridNitroHttpImpl() override = default;

  // ── Capabilities ───────────────────────────────────────────────────────────

  std::string engineVersion() override { return engineVersionString(); }
  bool supportsHttp3() override { return hasHttp3(); }
  bool supportsWebSockets() override { return hasWebSockets(); }
  bool supportsBrotli() override { return hasBrotli(); }
  bool supportsZstd() override { return hasZstd(); }
  int64_t bodyFinalizerAddress() override {
    return static_cast<int64_t>(
        reinterpret_cast<intptr_t>(&wire::freeDetachedBody));
  }
  int64_t adoptChunk(int64_t owner) override {
    return static_cast<int64_t>(reinterpret_cast<intptr_t>(
        adoptPayload(static_cast<uint64_t>(owner))));
  }
  int64_t chunkFinalizerAddress() override {
    return static_cast<int64_t>(
        reinterpret_cast<intptr_t>(&wire::freeAdoptedChunk));
  }

  int64_t allocRequestBody(int64_t length) override {
    if (length <= 0) return 0;
    auto body = std::make_unique<RequestBody>();
    try {
      body->resize(static_cast<size_t>(length));
    } catch (const std::bad_alloc&) {
      return 0;
    }
    const uint8_t* data = body->data();
    std::lock_guard<std::mutex> lock(dartBodiesMutex());
    dartBodies()[data] = std::move(body);
    return static_cast<int64_t>(reinterpret_cast<intptr_t>(data));
  }
  void freeRequestBody(int64_t address) override {
    takeDartBody(reinterpret_cast<const uint8_t*>(
        static_cast<intptr_t>(address)));
  }

  void resetNative() override {
    {
      std::lock_guard<std::mutex> lock(dartBodiesMutex());
      dartBodies().clear();
    }
    EngineRegistry::resetAll();
  }

  // ── Client role ────────────────────────────────────────────────────────────

  void configureClient(NitroCppBuffer config) override {
    role_.engine().configure(wire::decodeClientConfig(config));
  }

  void sendBuffered(NitroCppBuffer request, const uint8_t* body,
                    size_t body_length, NitroError*, int64_t dartPort) override {
    submit(request, body, body_length, RespMode::Buffered, dartPort);
  }

  void startStreamed(NitroCppBuffer request, const uint8_t* body,
                     size_t body_length, NitroError*,
                     int64_t dartPort) override {
    submit(request, body, body_length, RespMode::Streamed, dartPort);
  }

  NitroCppBuffer cachedResponse(NitroCppBuffer request) override {
    const RawRequest req = wire::decodeRequest(request);
    RawResponse response{};
    response.requestId = req.requestId;
    response.errorKind = NITRO_NITRO_HTTP_RAWERRORKIND_CACHE_MISS;

    const RawCacheMode mode = req.options.cacheMode;
    const std::shared_ptr<HttpCache> cache = EngineRegistry::cache();
    // `refresh` means "ask the origin", so a fresh entry is not an answer here.
    if (cache && mode != NITRO_NITRO_HTTP_RAWCACHEMODE_REFRESH) {
      const std::string method = wire::methodToken(req);
      CacheHit hit =
          cache->lookup(cache->keyFor(method, req.url, req.headers), mode,
                        method, req.headers, /*afterRevalidation=*/false,
                        /*countMisses=*/false);
      if (hit.outcome == CacheOutcome::Fresh) {
        response.errorKind = NITRO_NITRO_HTTP_RAWERRORKIND_NONE;
        response.statusCode = hit.statusCode;
        response.version = NITRO_NITRO_HTTP_RAWHTTPVERSION_UNKNOWN;
        response.finalUrl = req.url;
        response.headers = std::move(hit.headers);
        response.body = std::move(hit.body);
        response.fromCache = true;
        response.timings = wire::zeroTimings();
      }
    }
    return wire::encodeResponse(response).toBuffer();
  }

  void cancel(int64_t requestId) override { role_.engine().cancel(requestId); }
  void cancelAll() override { role_.engine().cancelAll(); }

  void cancelToken(int64_t tokenId, const std::string& reason) override {
    // Order matters. The flag goes up FIRST, on this thread, so every bound
    // transfer that is currently inside a curl write/read/progress callback —
    // on any client, not just this instance's — aborts at its very next block
    // without waiting to be scheduled. Only then are the engines told, and that
    // notification exists purely for transfers running no callbacks at all.
    nitrohttp::CancelRegistry::instance().cancel(tokenId, reason);
    nitrohttp::EngineRegistry::cancelTokenEverywhere(tokenId);
  }

  void releaseCancelToken(int64_t tokenId) override {
    nitrohttp::CancelRegistry::instance().release(tokenId);
  }

  void grantCredit(int64_t requestId, int64_t chunkCount,
                   int64_t ackedChunks) override {
    role_.engine().grantCredit(requestId, chunkCount, ackedChunks);
  }

  int64_t feedUploadChunk(int64_t requestId, const uint8_t* chunk,
                          size_t chunk_length) override {
    // Copies inside the engine's ring before returning — the arena dies here.
    return role_.engine().feedUpload(requestId, chunk, chunk_length);
  }

  int64_t uploadWrite(int64_t requestId, int64_t commitBytes,
                      int64_t reserveBytes, int64_t outAddress) override {
    if (outAddress == 0 || commitBytes < 0 || reserveBytes < 0) return 0;
    return role_.engine().uploadWrite(
               requestId, static_cast<size_t>(commitBytes),
               static_cast<size_t>(reserveBytes),
               reinterpret_cast<int64_t*>(static_cast<uintptr_t>(outAddress)))
               ? 1
               : 0;
  }

  void uploadRelease(int64_t requestId) override {
    role_.engine().uploadRelease(requestId);
  }

  void finishUpload(int64_t requestId) override {
    role_.engine().finishUpload(requestId);
  }

  void failUpload(int64_t requestId, const std::string& message) override {
    role_.engine().failUpload(requestId, message);
  }

  NitroCppBuffer getCookies(const std::string& url) override {
    // The engine hands back the whole jar; Dart filters by domain and path.
    // `url` is accepted for API symmetry and future native filtering.
    (void)url;
    return wire::encodeCookieList(role_.engine().cookies()).toBuffer();
  }

  void setCookie(NitroCppBuffer cookie) override {
    role_.engine().setCookie(wire::decodeCookie(cookie));
  }

  void clearCookies() override { role_.engine().clearCookies(); }
  void flushCookies() override { role_.engine().flushCookies(); }

  // ── Engine role ────────────────────────────────────────────────────────────

  void configureCache(NitroCppBuffer config) override {
    role_.requireEngineRole();
    EngineRegistry::configureCache(wire::decodeCacheConfig(config));
  }

  void prefetch(NitroCppBuffer request, NitroError*, int64_t dartPort) override {
    role_.requireEngineRole();
    PendingRequest pending;
    pending.req = wire::decodeRequest(request);
    pending.mode = RespMode::Prefetch;
    pending.dartPort = dartPort;
    pending.submittedAtMs = monotonicMs();
    EngineRegistry::prefetchEngine().submit(std::move(pending));
  }

  void clearCache() override {
    role_.requireEngineRole();
    EngineRegistry::clearCache();
  }

  NitroCppBuffer cacheStats() override {
    role_.requireEngineRole();
    return wire::encodeCacheStats(EngineRegistry::cacheStats()).toBuffer();
  }

  // ── WebSocket role ─────────────────────────────────────────────────────────

  void wsConnect(NitroCppBuffer config, NitroError*, int64_t dartPort) override {
    role_.socket().connect(wire::decodeWsConfig(config), dartPort);
  }

  int64_t wsSend(int64_t opcode, const uint8_t* payload,
                 size_t payload_length) override {
    return role_.socket().send(opcode, payload, payload_length);
  }

  void wsClose(int64_t code, const std::string& reason) override {
    role_.socket().close(code, reason);
  }

  void wsGrantCredit(int64_t frameCount, int64_t ackedFrames) override {
    role_.socket().grantCredit(frameCount, ackedFrames);
  }

 private:
  void submit(NitroCppBuffer request, const uint8_t* body, size_t bodyLen,
              RespMode mode, int64_t dartPort) {
    // Taken before anything can throw, so a block Dart filled is never left
    // in the registry.
    std::unique_ptr<RequestBody> owned =
        body != nullptr && bodyLen > 0 ? takeDartBody(body) : nullptr;
    PendingRequest pending;
    pending.req = wire::decodeRequest(request);  // deep copy
    if (body != nullptr && bodyLen > 0) {
      if (owned && owned->size() == bodyLen) {
        pending.body = std::move(*owned);
      } else {
        pending.body.assign(body, body + bodyLen);  // deep copy
      }
    }
    pending.mode = mode;
    pending.dartPort = dartPort;
    pending.submittedAtMs = monotonicMs();
    role_.engine().submit(std::move(pending));
  }

  /// Blocks handed out by `allocRequestBody` that no request has taken yet,
  /// by data address.
  static std::unordered_map<const uint8_t*, std::unique_ptr<RequestBody>>&
  dartBodies() {
    static auto* bodies =
        new std::unordered_map<const uint8_t*, std::unique_ptr<RequestBody>>();
    return *bodies;
  }
  static std::mutex& dartBodiesMutex() {
    static auto* mutex = new std::mutex();
    return *mutex;
  }
  static std::unique_ptr<RequestBody> takeDartBody(const uint8_t* data) {
    std::lock_guard<std::mutex> lock(dartBodiesMutex());
    const auto found = dartBodies().find(data);
    if (found == dartBodies().end()) return nullptr;
    std::unique_ptr<RequestBody> body = std::move(found->second);
    dartBodies().erase(found);
    return body;
  }

  RoleHandle role_;
};

/// The instance every stream is emitted through.
///
/// `emit_*` posts only to the ports registered against the emitting object:
/// the generated registry stores `add(instance, port)` and filters with
/// `snapshot(this)`. So this has to be the very object Dart subscribed on —
/// a second instance built for the purpose would look identical and deliver
/// nothing, which is how a wrong one fails: silently, with every stream simply
/// never producing.
///
/// Dart subscribes on `NitroHttpNative.engine`, the `engine`-keyed instance, so
/// the factory below hands it over as it creates it. Held as a `shared_ptr` so
/// the pointer stays valid even if Dart disposes its side, and replaced rather
/// than added to, so a hot restart emits through the new instance instead of
/// the abandoned one.
std::mutex g_emitterMtx;
std::shared_ptr<HybridNitroHttpImpl> g_emitter;

std::shared_ptr<HybridNitroHttpImpl> emitter() {
  std::lock_guard<std::mutex> lock(g_emitterMtx);
  return g_emitter;
}

void installSink() {
  StreamSink sink;
  // Nothing has subscribed before Dart builds the engine instance, so dropping
  // an emit that arrives first loses nothing.
  sink.chunk = [](RawChunk item) {
    if (auto e = emitter()) e->emit_chunks(item);
  };
  sink.event = [](NitroCppBuffer item) {
    if (auto e = emitter()) e->emit_events(item);
  };
  sink.wsFrame = [](RawWsFrame item) {
    if (auto e = emitter()) e->emit_wsFrames(item);
  };
  installStreamSink(std::move(sink));
}

std::shared_ptr<HybridNitroHttpNative> createInstance(const std::string& key) {
  auto instance = std::make_shared<HybridNitroHttpImpl>(key);
  if (key == "engine") {
    std::lock_guard<std::mutex> lock(g_emitterMtx);
    g_emitter = instance;
  }
  return instance;
}

void registerEverything() {
  installSink();
  // `nitro_http_register_factory` copies the std::function, so handing it the
  // address of a local is correct here.
  nitro_http_register_factory_typed(HybridNitroHttpNativeFactory(createInstance));
}

}  // namespace

// ── Auto-registration on library load ────────────────────────────────────────
#if defined(_WIN32)
namespace {
struct AutoRegister {
  AutoRegister() { registerEverything(); }
};
AutoRegister g_autoRegister;
}  // namespace
#else
__attribute__((constructor)) static void nitro_http_auto_register() {
  registerEverything();
}
#endif

// ── Apple unity translation unit ─────────────────────────────────────────────
// SwiftPM cannot reference `../src/engine/*.cpp` individually
// without a forwarder file per source. One `#include` here keeps the Apple
// build wiring at zero maintenance; CMake platforms compile the sources
// separately for better incremental builds.
#ifndef NITRO_HTTP_ENGINE_SEPARATE_TUS
#include "engine/EngineUnity.cpp"
#endif
