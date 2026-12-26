#include "chttp/tls/tls_context.hpp"

#include <cstring>
#include <string>

#if defined(CHTTP_ENABLE_TLS)
  #include <openssl/bio.h>
  #include <openssl/err.h>
  #include <openssl/ssl.h>
  #include <openssl/x509v3.h>

namespace chttp {

static const unsigned char kAlpnProtos[] = {
    2, 'h', '2',
    8, 'h', 't', 't', 'p', '/', '1', '.', '1'
};

static int alpn_select_cb(SSL*, const unsigned char** out, unsigned char* outlen,
                          const unsigned char* in, unsigned int inlen, void*) noexcept {
    if (SSL_select_next_proto(const_cast<unsigned char**>(out), outlen,
                              kAlpnProtos, sizeof(kAlpnProtos), in, inlen) == OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_NOACK;
}

bool TlsContext::is_supported() noexcept { return true; }

TlsContext::~TlsContext() noexcept {
    if (ctx_) {
        SSL_CTX_free(static_cast<SSL_CTX*>(ctx_));
        ctx_ = nullptr;
    }
}

bool TlsContext::init_server(std::string_view cert_pem_path, std::string_view key_pem_path,
                             bool enable_alpn_h2) noexcept {
    role_ = TlsRole::Server;
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return false;

    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_CIPHER_SERVER_PREFERENCE);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_SERVER);
    SSL_CTX_sess_set_cache_size(ctx, 16384);

    // High-performance AES-GCM / ChaCha20 TLS 1.3 ciphersuites
    SSL_CTX_set_ciphersuites(ctx, "TLS_AES_128_GCM_SHA256:TLS_CHACHA20_POLY1305_SHA256:TLS_AES_256_GCM_SHA384");

    std::string cert_s(cert_pem_path);
    std::string key_s(key_pem_path);
    if (SSL_CTX_use_certificate_chain_file(ctx, cert_s.c_str()) <= 0 ||
        SSL_CTX_use_PrivateKey_file(ctx, key_s.c_str(), SSL_FILETYPE_PEM) <= 0 ||
        SSL_CTX_check_private_key(ctx) <= 0) {
        SSL_CTX_free(ctx);
        return false;
    }

    if (enable_alpn_h2) {
        SSL_CTX_set_alpn_select_cb(ctx, alpn_select_cb, nullptr);
    }

    ctx_ = ctx;
    return true;
}

bool TlsContext::init_client(bool verify_peer, bool enable_alpn_h2) noexcept {
    role_ = TlsRole::Client;
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return false;

    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT);

    if (verify_peer) {
        SSL_CTX_set_default_verify_paths(ctx);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    } else {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    }

    if (enable_alpn_h2) {
        SSL_CTX_set_alpn_protos(ctx, kAlpnProtos, sizeof(kAlpnProtos));
    }

    ctx_ = ctx;
    return true;
}

TlsSession::TlsSession(const TlsContext& ctx, std::string_view sni_host) noexcept {
    if (!ctx.valid()) return;
    SSL* ssl = SSL_new(static_cast<SSL_CTX*>(ctx.native_handle()));
    if (!ssl) return;

    BIO* rbio = BIO_new(BIO_s_mem());
    BIO* wbio = BIO_new(BIO_s_mem());
    if (!rbio || !wbio) {
        if (rbio) BIO_free(rbio);
        if (wbio) BIO_free(wbio);
        SSL_free(ssl);
        return;
    }

    BIO_set_nbio(rbio, 1);
    BIO_set_nbio(wbio, 1);
    SSL_set_bio(ssl, rbio, wbio);

    if (ctx.role() == TlsRole::Server) {
        SSL_set_accept_state(ssl);
    } else {
        SSL_set_connect_state(ssl);
        if (!sni_host.empty()) {
            std::string host(sni_host);
            SSL_set_tlsext_host_name(ssl, host.c_str());
            // Verify certificate hostname / IP against peer when SSL_VERIFY_PEER is active.
            X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
            if (param) {
                if (X509_VERIFY_PARAM_set1_ip_asc(param, host.c_str()) != 1) {
                    X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
                    X509_VERIFY_PARAM_set1_host(param, host.c_str(), host.size());
                }
            }
        }
    }

    ssl_ = ssl;
    rbio_ = rbio;
    wbio_ = wbio;
}

TlsSession::~TlsSession() noexcept {
    if (ssl_) {
        SSL_free(static_cast<SSL*>(ssl_)); // frees attached BIOs too
        ssl_ = nullptr;
        rbio_ = nullptr;
        wbio_ = nullptr;
    }
}

TlsSession::TlsSession(TlsSession&& other) noexcept
    : ssl_(other.ssl_)
    , rbio_(other.rbio_)
    , wbio_(other.wbio_)
    , handshake_done_(other.handshake_done_)
    , alpn_len_(other.alpn_len_) {
    std::memcpy(alpn_buf_, other.alpn_buf_, sizeof(alpn_buf_));
    other.ssl_ = nullptr;
    other.rbio_ = nullptr;
    other.wbio_ = nullptr;
    other.handshake_done_ = false;
    other.alpn_len_ = 0;
}

TlsSession& TlsSession::operator=(TlsSession&& other) noexcept {
    if (this != &other) {
        if (ssl_) SSL_free(static_cast<SSL*>(ssl_));
        ssl_ = other.ssl_;
        rbio_ = other.rbio_;
        wbio_ = other.wbio_;
        handshake_done_ = other.handshake_done_;
        alpn_len_ = other.alpn_len_;
        std::memcpy(alpn_buf_, other.alpn_buf_, sizeof(alpn_buf_));
        other.ssl_ = nullptr;
        other.rbio_ = nullptr;
        other.wbio_ = nullptr;
        other.handshake_done_ = false;
        other.alpn_len_ = 0;
    }
    return *this;
}

std::string_view TlsSession::negotiated_alpn() const noexcept {
    return {alpn_buf_, alpn_len_};
}

std::size_t TlsSession::feed_encrypted(const std::uint8_t* data, std::size_t len) noexcept {
    if (!rbio_ || len == 0) return 0;
    const int n = BIO_write(static_cast<BIO*>(rbio_), data, static_cast<int>(len));
    return n > 0 ? static_cast<std::size_t>(n) : 0;
}

std::size_t TlsSession::drain_encrypted(std::uint8_t* dst, std::size_t cap) noexcept {
    if (!wbio_ || cap == 0) return 0;
    const int n = BIO_read(static_cast<BIO*>(wbio_), dst, static_cast<int>(cap));
    return n > 0 ? static_cast<std::size_t>(n) : 0;
}

TlsStatus TlsSession::do_handshake() noexcept {
    if (!ssl_) return TlsStatus::Error;
    if (handshake_done_) return TlsStatus::Ok;
    auto* ssl = static_cast<SSL*>(ssl_);
    const int r = SSL_do_handshake(ssl);
    if (r == 1) {
        handshake_done_ = true;
        const unsigned char* proto = nullptr;
        unsigned int plen = 0;
        SSL_get0_alpn_selected(ssl, &proto, &plen);
        if (proto && plen > 0 && plen <= sizeof(alpn_buf_)) {
            std::memcpy(alpn_buf_, proto, plen);
            alpn_len_ = plen;
        }
        return TlsStatus::Ok;
    }
    const int err = SSL_get_error(ssl, r);
    if (err == SSL_ERROR_WANT_READ) return TlsStatus::WantRead;
    if (err == SSL_ERROR_WANT_WRITE) return TlsStatus::WantWrite;
    return TlsStatus::Error;
}

TlsStatus TlsSession::read(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept {
    out_read = 0;
    if (!ssl_) return TlsStatus::Error;
    auto* ssl = static_cast<SSL*>(ssl_);
    const int n = SSL_read(ssl, dst, static_cast<int>(cap));
    if (n > 0) {
        out_read = static_cast<std::size_t>(n);
        return TlsStatus::Ok;
    }
    const int err = SSL_get_error(ssl, n);
    if (err == SSL_ERROR_WANT_READ) return TlsStatus::WantRead;
    if (err == SSL_ERROR_WANT_WRITE) return TlsStatus::WantWrite;
    if (err == SSL_ERROR_ZERO_RETURN) return TlsStatus::Closed;
    return TlsStatus::Error;
}

TlsStatus TlsSession::write(const std::uint8_t* src, std::size_t len, std::size_t& out_written) noexcept {
    out_written = 0;
    if (!ssl_) return TlsStatus::Error;
    auto* ssl = static_cast<SSL*>(ssl_);
    const int n = SSL_write(ssl, src, static_cast<int>(len));
    if (n > 0) {
        out_written = static_cast<std::size_t>(n);
        return TlsStatus::Ok;
    }
    const int err = SSL_get_error(ssl, n);
    if (err == SSL_ERROR_WANT_READ) return TlsStatus::WantRead;
    if (err == SSL_ERROR_WANT_WRITE) return TlsStatus::WantWrite;
    if (err == SSL_ERROR_ZERO_RETURN) return TlsStatus::Closed;
    return TlsStatus::Error;
}

void TlsSession::shutdown() noexcept {
    if (ssl_) SSL_shutdown(static_cast<SSL*>(ssl_));
}

} // namespace chttp

#else

namespace chttp {
bool TlsContext::is_supported() noexcept { return false; }
TlsContext::~TlsContext() noexcept = default;
bool TlsContext::init_server(std::string_view, std::string_view, bool) noexcept { return false; }
bool TlsContext::init_client(bool, bool) noexcept { return false; }
TlsSession::TlsSession(const TlsContext&, std::string_view) noexcept {}
TlsSession::~TlsSession() noexcept = default;
TlsSession::TlsSession(TlsSession&&) noexcept = default;
TlsSession& TlsSession::operator=(TlsSession&&) noexcept = default;
std::string_view TlsSession::negotiated_alpn() const noexcept { return {}; }
std::size_t TlsSession::feed_encrypted(const std::uint8_t*, std::size_t) noexcept { return 0; }
std::size_t TlsSession::drain_encrypted(std::uint8_t*, std::size_t) noexcept { return 0; }
TlsStatus TlsSession::do_handshake() noexcept { return TlsStatus::Error; }
TlsStatus TlsSession::read(std::uint8_t*, std::size_t, std::size_t&) noexcept { return TlsStatus::Error; }
TlsStatus TlsSession::write(const std::uint8_t*, std::size_t, std::size_t&) noexcept { return TlsStatus::Error; }
void TlsSession::shutdown() noexcept {}
} // namespace chttp

#endif
