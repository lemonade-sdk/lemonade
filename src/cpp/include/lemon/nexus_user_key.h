#pragma once

#include <cstdlib>
#include <nlohmann/json.hpp>
#include <string>
#if defined(LEMONADE_ENABLE_NEXUS) && LEMONADE_ENABLE_NEXUS
#include <LemonadeNexusSDK/lemonade_nexus.h>
#endif

#include "lemon/nexus_wire.h"

// Decisions shared by lemond and the tray's device-key carrier. Header-only: the tray
// does not link lemonade-server-core.
namespace lemon {
namespace nexus_user_key {

namespace field = nexus_access::field;

inline constexpr const char* kLoopbackUrlPrefix = "http://127.0.0.1:";
inline constexpr int kMaxPort = 65535;
inline constexpr size_t kMaxPortDigits = 5;
inline constexpr const char* kMsgNoStoredKey = "no device key is stored for this user";
inline constexpr const char* kMsgStoreLocked = "the OS keystore is locked or refused access";
inline constexpr const char* kMsgStoreUnsupported = "no usable OS keystore in this session";
inline constexpr const char* kMsgStoredKeyRejected = "the stored device key failed verification; remove it and create it again";
inline constexpr const char* kMsgStoreFailed = "the device key store failed (SDK error ";

inline bool wants_device_key(const nlohmann::json& status) {
    return status.is_object() && status.value(field::available, false) && status.value(field::enabled, false) &&
        status.value(field::needs_user_key, false);
}

/// True when lemond's `nexus/status` names `pubkey` as the key the network revoked
/// (`revoked_public_key`): its account was deleted, or the device was removed. The key
/// never authenticates again, so the holder removes it from the store and makes a new one.
inline bool key_revoked(const nlohmann::json& status, const std::string& pubkey) {
    return !pubkey.empty() && status.is_object() && status.value(field::revoked_public_key, std::string()) == pubkey;
}

inline std::string loopback_url(int port) { return kLoopbackUrlPrefix + std::to_string(port); }

inline int controller_port(const nlohmann::json& status) {
    if (!status.is_object()) return 0;
    const auto url = status.value(field::controller_url, std::string());
    const std::string_view prefix = kLoopbackUrlPrefix;
    if (url.size() <= prefix.size() || url.compare(0, prefix.size(), prefix) != 0) return 0;
    const auto digits = url.substr(prefix.size());
    if (digits.empty() || digits.size() > kMaxPortDigits || digits.find_first_not_of(nexus_access::kDecimalDigits) != std::string::npos) {
        return 0;
    }
    const long port = std::strtol(digits.c_str(), nullptr, 10);
    return port >= 1 && port <= kMaxPort ? static_cast<int>(port) : 0;
}

#if defined(LEMONADE_ENABLE_NEXUS) && LEMONADE_ENABLE_NEXUS
inline std::string store_failure_text(int code) {
    switch (code) {
    case LN_ERR_NOT_FOUND: return kMsgNoStoredKey;
    case LN_ERR_AUTH: return kMsgStoreLocked;
    case LN_ERR_UNSUPPORTED: return kMsgStoreUnsupported;
    case LN_ERR_REJECTED: return kMsgStoredKeyRejected;
    default: return kMsgStoreFailed + std::to_string(code) + ")";
    }
}
#endif

}
}
