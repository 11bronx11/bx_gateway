#include "tls_priv.h"

#include <algorithm>
#include <cerrno>
#include <openssl/err.h>
#include <openssl/provider.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>
#include <arpa/inet.h>

namespace bronx{
namespace{

constexpr unsigned char http11[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};

int Version(TlsVersion version){
    return version == TlsVersion::V12 ? TLS1_2_VERSION : TLS1_3_VERSION;
}

TlsCtx MakeCtx(bool server, const TlsPolicy& policy){
    TlsCtx ctx(SSL_CTX_new(server ? TLS_server_method() : TLS_client_method()), SSL_CTX_free);
    if(!ctx || !SSL_CTX_set_min_proto_version(ctx.get(), Version(policy.minVersion))
            || !SSL_CTX_set_max_proto_version(ctx.get(), Version(policy.maxVersion))
            || !SSL_CTX_set_max_early_data(ctx.get(), 0)){
        return {nullptr, SSL_CTX_free};
    }
    SSL_CTX_set_options(ctx.get(), SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    SSL_CTX_set_mode(ctx.get(), SSL_MODE_RELEASE_BUFFERS | SSL_MODE_ENABLE_PARTIAL_WRITE);
    SSL_CTX_set_timeout(ctx.get(), policy.sessionTimeout.count());
    return ctx;
}

bool ValidPolicy(const TlsPolicy& policy){
    using namespace std::chrono;
    return Version(policy.minVersion) <= Version(policy.maxVersion)
        && policy.ioTimeout > milliseconds::zero() && policy.ioTimeout <= hours(24)
        && policy.sessionTimeout > seconds::zero() && policy.sessionTimeout <= hours(24 * 7);
}

bool NewTicket(TlsTicket& key){
    return RAND_bytes(key.name.data(), key.name.size()) == 1
        && RAND_priv_bytes(key.cipher.data(), key.cipher.size()) == 1
        && RAND_priv_bytes(key.auth.data(), key.auth.size()) == 1;
}

// Profile loading is unattended, including when a private key is encrypted.
int NoPassword(char*, int, int, void*){
    return 0;
}

bool IpAddress(const std::string& name){
    std::array<unsigned char, 16> ip{};
    return inet_pton(AF_INET, name.c_str(), ip.data()) == 1
        || inet_pton(AF_INET6, name.c_str(), ip.data()) == 1;
}

void AddKeyPart(std::string& key, std::string_view part){
    key.append(std::to_string(part.size())).append(1, ':').append(part);
}

}

void SaveTlsErrors(TlsError& error){
    while(unsigned long code = ERR_get_error()){
        if(error.ncode < error.codes.size()) error.codes[error.ncode++] = code;
        if(ERR_GET_LIB(code) == ERR_LIB_SSL
                && ERR_GET_REASON(code) == SSL_R_UNEXPECTED_EOF_WHILE_READING
                && error.why == TlsWhy::Protocol){
            error.why = TlsWhy::Truncated;
        }
    }
}

bool NormalizeTlsName(std::string_view name, std::string& out){
    if(name.ends_with('.')) name.remove_suffix(1);
    if(name.empty() || name.size() > 253 || name.ends_with('.')) return false;
    out.clear();
    out.reserve(name.size());
    while(!name.empty()){
        auto label = name.substr(0, name.find('.'));
        if(label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-'){
            return false;
        }
        if(!out.empty()) out.push_back('.');
        for(char c : label){
            if(c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if(!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')){
                return false;
            }
            out.push_back(c);
        }
        name.remove_prefix(std::min(name.size(), label.size() + 1));
    }
    return true;
}

bool SetTlsPeer(SSL* ssl, const TlsPeer& peer, TlsConnection& conn){
    if(peer.name.empty() || peer.name.find('\0') != std::string::npos
            || peer.endpoint.size() > 1024){
        return false;
    }
    std::string name;
    std::string sni;
    if(IpAddress(peer.name)){
        name = peer.name;
        if(!X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), name.c_str())) return false;
    } else {
        if(!NormalizeTlsName(peer.name, name) || !SSL_set1_host(ssl, name.c_str())) return false;
        SSL_set_hostflags(ssl, X509_CHECK_FLAG_NEVER_CHECK_SUBJECT
                               | X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        sni = name;
    }
    if(!peer.sni.empty() && (!NormalizeTlsName(peer.sni, sni) || IpAddress(sni))) return false;
    if(!sni.empty() && !SSL_set_tlsext_host_name(ssl, sni.c_str())) return false;
    if(SSL_set_alpn_protos(ssl, http11, sizeof(http11)) != 0) return false;

    // Each profile/generation has its own cache.
    AddKeyPart(conn.sessionKey, peer.endpoint);
    AddKeyPart(conn.sessionKey, std::to_string(peer.port));
    AddKeyPart(conn.sessionKey, name);
    AddKeyPart(conn.sessionKey, sni);
    AddKeyPart(conn.sessionKey, "http/1.1");
    return true;
}

bool BxTlsConfig::Init(TlsError& error){
    static const TlsError initError = [] {
        TlsError result;
        ERR_clear_error();
        if(!OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr)
                || OpenSSL_version_num() != OPENSSL_VERSION_NUMBER
                || !OSSL_PROVIDER_available(nullptr, "default")){
            result.why = TlsWhy::Resource;
            SaveTlsErrors(result);
        }
        return result;
    }();
    error = initError;
    return error.why == TlsWhy::None;
}

BxTlsConfig::BxTlsConfig(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)){
}

BxTlsConfig::~BxTlsConfig() = default;

BxTlsConfig::ptr BxTlsConfig::Server(const TlsServerConfig& config, TlsError& error){
    if(!Init(error)) return {};
    ERR_clear_error();
    error.why = TlsWhy::Protocol;
    if(!ValidPolicy(config.policy) || !config.fallback.names.empty()
            || config.sessionIds > 65536 || config.tickets > 2){
        return {};
    }

    auto impl = std::make_unique<Impl>();
    impl->policy = config.policy;
    auto keys = std::make_shared<std::vector<TlsTickets>>(config.sites.size() + 1);
    auto setup = [&](SSL_CTX* ctx){
        SSL_CTX_set_client_hello_cb(ctx, Impl::clientHello, impl.get());
        SSL_CTX_set_tlsext_servername_callback(ctx, Impl::servername);
        SSL_CTX_set_alpn_select_cb(ctx, Impl::alpn, impl.get());
        SSL_CTX_set_session_cache_mode(ctx, config.sessionIds ? SSL_SESS_CACHE_SERVER
                                                            : SSL_SESS_CACHE_OFF);
        SSL_CTX_sess_set_cache_size(ctx, config.sessionIds);
        if(!config.tickets) SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);
        return SSL_CTX_set_num_tickets(ctx, config.tickets)
            && SSL_CTX_set_tlsext_ticket_key_evp_cb(ctx, Impl::ticket);
    };
    auto add = [&](const TlsSite& input){
        const size_t index = impl->sites.size();
        for(const auto& pattern : input.names){
            const bool wild = pattern.starts_with("*.");
            std::string name;
            if(!NormalizeTlsName(std::string_view(pattern).substr(wild ? 2 : 0), name)
                    || IpAddress(name) || (wild && name.find('.') == std::string::npos)){
                return false;
            }
            auto& table = wild ? impl->wildcard : impl->exact;
            if(!table.emplace(std::move(name), index).second) return false;
        }
        TlsServerSite site;
        site.ctx = MakeCtx(true, config.policy);
        if(!site.ctx || input.chain.empty() || input.key.empty()) return false;
        SSL_CTX* ctx = site.ctx.get();
        SSL_CTX_set_default_passwd_cb(ctx, NoPassword);
        if(!SSL_CTX_use_certificate_chain_file(ctx, input.chain.c_str())
                || !SSL_CTX_use_PrivateKey_file(ctx, input.key.c_str(), SSL_FILETYPE_PEM)
                || !SSL_CTX_check_private_key(ctx)
                || RAND_bytes(site.id.data(), site.id.size()) != 1
                || (config.tickets && !NewTicket((*keys)[index].current))
                || !setup(ctx)){
            return false;
        }
        impl->sites.push_back(std::move(site));
        return true;
    };
    impl->ctx = MakeCtx(true, config.policy);
    if(!impl->ctx || !setup(impl->ctx.get()) || !add(config.fallback)
            || !std::all_of(config.sites.begin(), config.sites.end(),
                           [&](const TlsSite& site){ return !site.names.empty() && add(site); })){
        SaveTlsErrors(error);
        return {};
    }
    if(config.tickets) impl->tickets = std::move(keys);
    error = {};
    return ptr(new BxTlsConfig(std::move(impl)));
}

BxTlsConfig::ptr BxTlsConfig::Client(const TlsClientConfig& config, TlsError& error){
    if(!Init(error)) return {};
    ERR_clear_error();
    error.why = TlsWhy::Protocol;
    if(!ValidPolicy(config.policy) || config.ca.empty()
            || config.sessionsPerPeer > 16 || config.sessions > 65536){
        return {};
    }
    auto impl = std::make_unique<Impl>();
    impl->policy = config.policy;
    impl->ctx = MakeCtx(false, config.policy);
    if(!impl->ctx || !SSL_CTX_load_verify_file(impl->ctx.get(), config.ca.c_str())){
        SaveTlsErrors(error);
        return {};
    }
    SSL_CTX_set_verify(impl->ctx.get(), SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_session_cache_mode(impl->ctx.get(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL);
    SSL_CTX_sess_set_new_cb(impl->ctx.get(), NewTlsSession);
    impl->cache = std::make_unique<TlsSessions>(config);
    error = {};
    return ptr(new BxTlsConfig(std::move(impl)));
}

std::chrono::milliseconds BxTlsConfig::ioTimeout() const{
    return impl_->policy.ioTimeout;
}

bool BxTlsConfig::validPeer(const TlsPeer& peer) const{
    std::string name;
    if(!impl_->cache || peer.name.find('\0') != std::string::npos || peer.endpoint.size() > 1024){
        return false;
    }
    return (IpAddress(peer.name) || NormalizeTlsName(peer.name, name))
        && (peer.sni.empty() || (NormalizeTlsName(peer.sni, name) && !IpAddress(name)));
}

bool BxTlsConfig::rotateTickets(TlsError& error) const{
    std::lock_guard lock(impl_->mutex);
    error = {};
    const auto previous = impl_->tickets.load();
    if(impl_->retired || !previous) return true;

    auto keys = std::make_shared<std::vector<TlsTickets>>(impl_->sites.size());
    const auto due = TlsClock::now() + impl_->policy.sessionTimeout;
    ERR_clear_error();
    for(size_t i = 0; i < keys->size(); ++i){
        auto& next = (*keys)[i];
        if(!NewTicket(next.current)){
            error.why = TlsWhy::Resource;
            SaveTlsErrors(error);
            return false;
        }
        next.previous = std::make_shared<TlsTicket>((*previous)[i].current);
        next.previousDue = due;
    }
    impl_->tickets = std::move(keys);
    return true;
}

void BxTlsConfig::retire() const{
    if(impl_->cache) impl_->cache->retire();
    std::lock_guard lock(impl_->mutex);
    impl_->retired = true;
}

int BxTlsConfig::Impl::clientHello(SSL* ssl, int* alert, void* data) noexcept{
    try{
        auto& impl = *static_cast<Impl*>(data);
        auto& conn = *static_cast<TlsConnection*>(SSL_get_app_data(ssl));
        const unsigned char* ext = nullptr;
        size_t len = 0;
        size_t index = 0;
        if(SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_server_name, &ext, &len)){
            auto word = [&](size_t i){ return (size_t(ext[i]) << 8) | ext[i + 1]; };
            std::string name;
            if(len < 6 || word(0) != len - 2 || ext[2] != TLSEXT_NAMETYPE_host_name
                    || word(3) != len - 5
                    || !NormalizeTlsName({reinterpret_cast<const char*>(ext + 5), len - 5}, name)
                    || IpAddress(name)){
                *alert = SSL_AD_UNRECOGNIZED_NAME;
                return SSL_CLIENT_HELLO_ERROR;
            }
            if(auto it = impl.exact.find(name); it != impl.exact.end()){
                index = it->second;
            } else if(auto dot = name.find('.'); dot != std::string::npos){
                if(auto wild = impl.wildcard.find(name.substr(dot + 1)); wild != impl.wildcard.end()){
                    index = wild->second;
                }
            }
            if(!index){
                *alert = SSL_AD_UNRECOGNIZED_NAME;
                return SSL_CLIENT_HELLO_ERROR;
            }
        }
        if(!impl.policy.allowNoAlpn
                && !SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_application_layer_protocol_negotiation,
                                             &ext, &len)){
            *alert = SSL_AD_NO_APPLICATION_PROTOCOL;
            return SSL_CLIENT_HELLO_ERROR;
        }

        const auto& site = impl.sites[index];
        if(SSL_set_SSL_CTX(ssl, site.ctx.get())
                && SSL_set_session_id_context(ssl, site.id.data(), site.id.size())){
            conn.site = index;
            return SSL_CLIENT_HELLO_SUCCESS;
        }
    } catch(...){
        // Keep C++ exceptions behind the OpenSSL callback boundary.
    }
    *alert = SSL_AD_INTERNAL_ERROR;
    return SSL_CLIENT_HELLO_ERROR;
}

int BxTlsConfig::Impl::servername(SSL* ssl, int*, void*) noexcept{
    return SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name) ? SSL_TLSEXT_ERR_OK
                                                           : SSL_TLSEXT_ERR_NOACK;
}

int BxTlsConfig::Impl::alpn(SSL*, const unsigned char** out, unsigned char* len,
                           const unsigned char* in, unsigned int size, void*) noexcept{
    unsigned char* chosen = nullptr;
    if(SSL_select_next_proto(&chosen, len, http11, sizeof(http11), in, size) != OPENSSL_NPN_NEGOTIATED){
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    *out = chosen;
    return SSL_TLSEXT_ERR_OK;
}

}
