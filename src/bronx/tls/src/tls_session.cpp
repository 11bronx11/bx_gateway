#include "tls_priv.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/params.h>
#include <openssl/rand.h>

namespace bronx{

TlsSessions::TlsSessions(const TlsClientConfig& config)
    : perPeer_(config.sessionsPerPeer)
    , limit_(config.sessions)
    , maxBytes_(config.sessionBytes)
    , timeout_(config.policy.sessionTimeout){
}

void TlsSessions::remove(Entries::iterator entry, Entries& removed){
    const auto [begin, end] = index_.equal_range(entry->first);
    auto it = std::find_if(begin, end, [&](const auto& item){ return item.second == entry; });
    index_.erase(it);
    bytes_ -= entry->second.bytes;
    removed.splice(removed.end(), entries_, entry);
}

TlsSessionEntry TlsSessions::take(const std::string& key){
    Entries removed;
    TlsSessionEntry result;
    {
        std::lock_guard lock(mutex_);
        const auto [begin, end] = index_.equal_range(key);
        const auto now = TlsClock::now();
        const auto wall = std::time(nullptr);
        auto best = entries_.end();
        for(auto it = begin; it != end;){
            auto entry = (it++)->second;
            auto& item = entry->second;
            if(item.due <= now || item.validUntil <= wall){
                remove(entry, removed);
            } else if(best == entries_.end() || item.due > best->second.due){
                best = entry;
            }
        }
        if(best != entries_.end()){
            result = best->second;
            if(SSL_SESSION_get_protocol_version(result.session.get()) == TLS1_3_VERSION){
                remove(best, removed);
            } else {
                entries_.splice(entries_.begin(), entries_, best);
            }
        }
    }
    return result;
}

void TlsSessions::put(const std::string& key, TlsSession session, time_t validUntil){
    if(!perPeer_ || !limit_) return;
    auto now = std::time(nullptr);
    auto until = std::min<time_t>(validUntil, SSL_SESSION_get_time(session.get())
                                          + SSL_SESSION_get_timeout(session.get()));
    int der = i2d_SSL_SESSION(session.get(), nullptr);
    if(der <= 0 || until <= now || !SSL_SESSION_is_resumable(session.get())) return;
    // Account for duplicated keys, cached certificates and node overhead as well as DER.
    size_t bytes = size_t(der) * 2 + 2 * key.size() + 2048;
    if(bytes > maxBytes_) return;
    auto due = TlsClock::now() + std::min(timeout_, std::chrono::seconds(until - now));
    Entries removed;
    Entries incoming;
    incoming.emplace_back(key, TlsSessionEntry{std::move(session), due, until, bytes});
    std::lock_guard lock(mutex_);
    if(retired_) return;
    auto [begin, end] = index_.equal_range(key);
    if(size_t(std::distance(begin, end)) >= perPeer_){
        auto oldest = std::min_element(begin, end, [](const auto& a, const auto& b){
            return a.second->second.due < b.second->second.due;
        });
        remove(oldest->second, removed);
    }
    while(entries_.size() >= limit_ || bytes_ > maxBytes_ - bytes) remove(std::prev(entries_.end()), removed);
    index_.emplace(key, incoming.begin());
    entries_.splice(entries_.begin(), incoming);
    bytes_ += bytes;
}

void TlsSessions::retire(){
    Entries removed;
    {
        std::lock_guard lock(mutex_);
        retired_ = true;
        index_.clear();
        removed.splice(removed.end(), entries_);
        bytes_ = 0;
    }
}

TlsTicket::~TlsTicket(){
    OPENSSL_cleanse(cipher.data(), cipher.size());
    OPENSSL_cleanse(auth.data(), auth.size());
}

int BxTlsConfig::Impl::ticket(SSL* ssl, unsigned char* name, unsigned char* iv,
                               EVP_CIPHER_CTX* cipher, EVP_MAC_CTX* auth, int encrypt) noexcept{
    const auto& conn = *static_cast<const TlsConnection*>(SSL_get_app_data(ssl));
    const auto snapshot = conn.tickets->load();
    if(!snapshot) return 0;
    const auto& keys = (*snapshot)[conn.site];
    const TlsTicket* key = &keys.current;
    int result = 1;
    if(encrypt){
        std::memcpy(name, key->name.data(), key->name.size());
        if(RAND_bytes(iv, EVP_CIPHER_get_iv_length(EVP_aes_256_cbc())) != 1) return -1;
    } else if(CRYPTO_memcmp(name, key->name.data(), key->name.size()) != 0){
        if(!keys.previous || keys.previousDue <= TlsClock::now()
                || CRYPTO_memcmp(name, keys.previous->name.data(), key->name.size()) != 0){
            return 0;
        }
        key = keys.previous.get();
        result = 2;
    }

    char digest[] = "SHA256";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest, 0),
        OSSL_PARAM_construct_end()
    };
    if(!EVP_CipherInit_ex(cipher, EVP_aes_256_cbc(), nullptr, key->cipher.data(), iv, encrypt)
            || !EVP_MAC_init(auth, key->auth.data(), key->auth.size(), params)){
        return -1;
    }
    return result;
}

int NewTlsSession(SSL* ssl, SSL_SESSION* session) noexcept{
    try{
        auto& conn = *static_cast<TlsConnection*>(SSL_get_app_data(ssl));
        // Detached from the live SSL so its shutdown cannot invalidate the cached copy.
        auto* copy = SSL_SESSION_dup(session);
        if(!copy) return 0;
        TlsSession ref(copy, SSL_SESSION_free);
        if(conn.confirmed){
            conn.cache->put(conn.sessionKey, std::move(ref), conn.validUntil);
        } else if(conn.count < conn.sessions.size()){
            conn.sessions[conn.count++] = std::move(ref);
        }
    } catch(...){
        // A cache allocation failure leaves the connection usable.
    }
    return 0;
}

void ConfirmTlsSession(SSL* ssl, TlsConnection& conn){
    if(!conn.cache || conn.confirmed) return;
    conn.confirmed = true;
    conn.validUntil = conn.candidate.validUntil;
    if(!SSL_session_reused(ssl)){
        auto chain = SSL_get0_verified_chain(ssl);
        time_t due = 0;
        for(int i = 0; i < sk_X509_num(chain); ++i){
            std::tm tm{};
            if(!ASN1_TIME_to_tm(X509_get0_notAfter(sk_X509_value(chain, i)), &tm)){
                due = 0;
                break;
            }
            const auto until = timegm(&tm);
            due = i == 0 ? until : std::min(due, until);
        }
        conn.validUntil = due;
    }
    conn.candidate = {};
    // Cache insertion is optional. The validated transport is already established.
    for(auto& pending : conn.sessions){
        if(!pending) continue;
        try{
            conn.cache->put(conn.sessionKey, std::move(pending), conn.validUntil);
        } catch(...){
        }
    }
    ERR_clear_error();
}

}
