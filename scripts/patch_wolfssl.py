from pathlib import Path

Import("env")


PROJECT_DIR = Path(env.subst("$PROJECT_DIR"))
MARKER = "/* CrossPoint wolfSSL compatibility overrides */"
OVERRIDES = f"""

{MARKER}
#undef NO_DH
#ifndef HAVE_FFDHE_2048
#define HAVE_FFDHE_2048
#endif
/* MEMFIX-PORT: fast math covers up to 2048-bit operands (RSA-1024/2048 and
   FFDHE-2048); RSA-2048/3072/4096 run on the SP code (WOLFSSL_HAVE_SP_RSA plus
   WOLFSSL_SP_4096 here), which uses fixed arrays, so RSA-4096 keys (the
   public-CA maximum, ISRG Root X1 included) still verify. Every fp_int is sized
   by FP_MAX_BITS, so 4096 keeps an RsaKey to ~4KB and halves every SMALL_STACK
   temp: a full handshake must fit beside the File Transfer server. */
#undef FP_MAX_BITS
#define FP_MAX_BITS 4096
#ifndef WOLFSSL_SP_4096
#define WOLFSSL_SP_4096
#endif
/* Client-side TLS 1.3 session tickets (RFC 8446 s4.6.1). A resumed handshake
   sends no certificate chain, so it skips both the chain transfer and the
   signature verification that dominate a full handshake here: WOLFSSL_SMALL_STACK
   puts every bignum temp on the heap, and cert verification wants dozens at once. Device capture (opds_debug.txt):
   53 resume hops of one download cost 100,655ms of handshake against 274,268ms
   wall -- 37% of the transfer -- at 1,634ms each, and the handshake flight is
   also the session's heap peak (~35-43KB) on a device whose largest free block
   sits near 14KB. Costs ~1KB of persistent heap for the cached session plus
   its ticket (staticTicket is SESSION_TICKET_LEN bytes). Both yapaa hosts were
   verified with openssl s_client -sess_out/-sess_in to issue AND accept 1.3
   tickets ("Reused, TLSv1.3"). */
#ifndef HAVE_SESSION_TICKET
#define HAVE_SESSION_TICKET
#endif
/* Arduino-wolfSSL always defines DEBUG_WOLFSSL, but SecureClient turns the
   trace on only in FREEINK_WOLFSSL_DEBUG builds. Drop it otherwise so the trace
   code and strings are not linked. Set the flag for all sources (build_flags),
   not just SecureNet, to keep the trace. */
#ifndef FREEINK_WOLFSSL_DEBUG
#undef DEBUG_WOLFSSL
#endif
"""


def patch_user_settings(path: Path) -> None:
    text = path.read_text()
    if MARKER in text:
        text = text.split(MARKER, 1)[0].rstrip()
    path.write_text(text + OVERRIDES + "\n")
    print(f"Patched wolfSSL settings: {path.relative_to(PROJECT_DIR)}")


for settings in PROJECT_DIR.glob(".pio/libdeps/*/Arduino-wolfSSL/src/user_settings.h"):
    patch_user_settings(settings)


# SecureClient::reserveFullRecord() grows the input buffer once per download
# connection. Stock wolfSSL frees it again after every record, so these patches
# keep a reserved buffer until wolfSSL_free(), and free an empty buffer before
# growing it so a 16KB record does not need both blocks at once.
SHRINK_BEFORE = """    if (!forcedFree && (usedLength > STATIC_BUFFER_LEN ||
            ssl->buffers.clearOutputBuffer.length > 0))
        return;
"""

SHRINK_AFTER = SHRINK_BEFORE + """
#ifdef FREEINK_WOLFSSL_RETAIN_INPUT_BUFFER
    /* Keep only SecureClient's reservation; must equal kFullRecordCapacity. */
    if (!forcedFree && usedLength == 0 &&
            ssl->buffers.inputBuffer.bufferSize == MAX_RECORD_SIZE + 256 + 64) {
        ForceZero(ssl->buffers.inputBuffer.buffer,
            ssl->buffers.inputBuffer.length);
        ssl->buffers.inputBuffer.idx = 0;
        ssl->buffers.inputBuffer.length = 0;
        return;
    }
#endif
"""

GROW_BEFORE = """    if (usedLength < 0 || size < 0) {
        WOLFSSL_MSG("GrowInputBuffer() called with negative number");
        return BAD_FUNC_ARG;
    }
"""

GROW_AFTER = GROW_BEFORE + """
#ifdef FREEINK_WOLFSSL_RELEASE_EMPTY_INPUT_BUFFER
    /* Free a fully read buffer first, so the old and new blocks do not coexist. */
    if (usedLength == 0 && ssl->buffers.inputBuffer.dynamicFlag &&
            ssl->buffers.inputBuffer.idx == ssl->buffers.inputBuffer.length)
        ShrinkInputBuffer(ssl, FORCED_FREE);
#endif
"""

# The retained size above must match the SDK's reservation size.
SDK_CAPACITY = "constexpr int kFullRecordCapacity = (1 << 14) + 256 + 64;"
SDK_CLIENT = PROJECT_DIR / "freeink-sdk/libs/network/SecureNet/src/SecureClient.cpp"


def patch_internal(env, node):
    upstream = Path(node.srcnode().get_abspath()).resolve()
    library = upstream.parents[2]
    if upstream.parent.parent.name != "src" or upstream.parent.name != "src" or library.name != "Arduino-wolfSSL":
        return node
    source = upstream.read_text(encoding="utf-8")
    version = (library / "library.properties").read_text(encoding="utf-8")
    if "\nversion=5.7.2\n" not in version or source.count(SHRINK_BEFORE) != 1 or source.count(GROW_BEFORE) != 1:
        raise RuntimeError("Review the wolfSSL input buffer patch for this wolfSSL version")
    if SDK_CAPACITY not in SDK_CLIENT.read_text(encoding="utf-8"):
        raise RuntimeError("Review the wolfSSL input buffer patch for this SDK's kFullRecordCapacity")

    patched = source.replace(SHRINK_BEFORE, SHRINK_AFTER).replace(GROW_BEFORE, GROW_AFTER)
    target = Path(env.subst("$BUILD_DIR")) / "patched/wolfssl_internal.c"
    if not target.is_file() or target.read_text(encoding="utf-8") != patched:
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(patched, encoding="utf-8")
        print(f"Patched wolfSSL input buffer: {target}")
    return env.File(str(target))


env.AddBuildMiddleware(patch_internal, "*internal.c")
