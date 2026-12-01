// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace mc12::hostif
{
inline constexpr const char* directory = "/run/mc12-host-interface";

struct Credential
{
    std::string salt;
    std::string digest;
    std::string generation;
};

struct State
{
    std::string owner;
    std::optional<Credential> firmware;
    bool enabled = false;
    bool biosInventoryTransferComplete = true;
    std::string transferGeneration;
};

inline bool isBootstrapUser(std::string_view name)
{
    return name == "HostAutoFW";
}

inline const Credential* credentialFor(const State& state,
                                       std::string_view username)
{
    return state.enabled && username == "HostAutoFW" && state.firmware
               ? &*state.firmware : nullptr;
}

namespace detail
{
class Fd
{
  public:
    explicit Fd(int value = -1) : value(value) {}
    ~Fd() { if (value >= 0) ::close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return value; }
  private:
    int value;
};

inline std::string hex(const unsigned char* data, size_t size)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string result(size * 2, '\0');
    for (size_t i = 0; i < size; ++i)
    {
        result[i * 2] = digits[data[i] >> 4];
        result[i * 2 + 1] = digits[data[i] & 15];
    }
    return result;
}

inline bool isHex(std::string_view value, size_t size)
{
    if (value.size() != size) return false;
    for (char c : value)
    {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

inline std::optional<std::string> randomId()
{
    std::array<unsigned char, 16> bytes{};
    size_t done = 0;
    while (done < bytes.size())
    {
        ssize_t count = ::getrandom(bytes.data() + done, bytes.size() - done, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return std::nullopt;
        done += static_cast<size_t>(count);
    }
    return hex(bytes.data(), bytes.size());
}

inline std::optional<std::string> digest(std::string_view salt,
                                        std::string_view password)
{
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (context == nullptr) return std::nullopt;
    std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
    unsigned int size = 0;
    bool ok = EVP_DigestInit_ex(context, EVP_sha512(), nullptr) == 1 &&
              EVP_DigestUpdate(context, salt.data(), salt.size()) == 1 &&
              EVP_DigestUpdate(context, password.data(), password.size()) == 1 &&
              EVP_DigestFinal_ex(context, bytes.data(), &size) == 1;
    EVP_MD_CTX_free(context);
    if (!ok || size != 64) return std::nullopt;
    return hex(bytes.data(), size);
}

inline bool safeFile(int fd)
{
    struct stat st{};
    return fd >= 0 && ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
           st.st_uid == 0 && (st.st_mode & 077) == 0 && st.st_nlink == 1;
}

inline bool safeDirectory(const std::string& path)
{
    struct stat st{};
    struct statfs fs{};
    // Refuse persistent backing even if /run is misconfigured or bind-mounted.
    constexpr long tmpfsMagic = 0x01021994;
    return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == 0 && (st.st_mode & 077) == 0 &&
           ::statfs(path.c_str(), &fs) == 0 && fs.f_type == tmpfsMagic;
}

inline std::optional<std::string> read(int fd, size_t maximum)
{
    if (!safeFile(fd)) return std::nullopt;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > maximum) return std::nullopt;
    std::string result(static_cast<size_t>(st.st_size), '\0');
    size_t done = 0;
    while (done < result.size())
    {
        ssize_t count = ::pread(fd, result.data() + done, result.size() - done,
                                 static_cast<off_t>(done));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return std::nullopt;
        done += static_cast<size_t>(count);
    }
    return result;
}

inline bool write(int fd, std::string_view text)
{
    size_t done = 0;
    while (done < text.size())
    {
        ssize_t count = ::write(fd, text.data() + done, text.size() - done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        done += static_cast<size_t>(count);
    }
    return true;
}

inline nlohmann::json encode(const std::optional<Credential>& credential)
{
    if (!credential) return nullptr;
    return {{"salt", credential->salt}, {"digest", credential->digest},
            {"generation", credential->generation}};
}

inline bool decode(const nlohmann::json& json,
                    std::optional<Credential>& credential)
{
    if (json.is_null()) return true;
    if (!json.is_object() || !json.contains("salt") ||
        !json.contains("digest") || !json.contains("generation") ||
        !json["salt"].is_string() || !json["digest"].is_string() ||
        !json["generation"].is_string()) return false;
    Credential parsed{json["salt"].get<std::string>(),
                      json["digest"].get<std::string>(),
                      json["generation"].get<std::string>()};
    if (!isHex(parsed.salt, 32) || !isHex(parsed.digest, 128) ||
        !isHex(parsed.generation, 32)) return false;
    credential = std::move(parsed);
    return true;
}
} // namespace detail

inline std::optional<Credential> makeCredential(std::string_view password)
{
    auto salt = detail::randomId();
    auto generation = detail::randomId();
    if (!salt || !generation) return std::nullopt;
    auto hash = detail::digest(*salt, password);
    if (!hash) return std::nullopt;
    return Credential{std::move(*salt), std::move(*hash), std::move(*generation)};
}

inline bool verifyPassword(const Credential& credential,
                            std::string_view password)
{
    if (password.size() != 12 || !detail::isHex(credential.salt, 32) ||
        !detail::isHex(credential.digest, 128)) return false;
    auto hash = detail::digest(credential.salt, password);
    return hash && CRYPTO_memcmp(hash->data(), credential.digest.data(),
                                  credential.digest.size()) == 0;
}

// A separate locked inode survives state-file atomic replacement. Kernel lock
// release on owner death invalidates credentials without waiting for a restart.
inline std::optional<State> readState(const std::string& path = directory)
{
    if (!detail::safeDirectory(path)) return std::nullopt;
    detail::Fd lock(::open((path + "/owner.lock").c_str(),
                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    auto owner = detail::read(lock.get(), 32);
    if (!owner || !detail::isHex(*owner, 32)) return std::nullopt;
    if (::flock(lock.get(), LOCK_SH | LOCK_NB) == 0) return std::nullopt;
    if (errno != EWOULDBLOCK && errno != EAGAIN) return std::nullopt;
    detail::Fd file(::open((path + "/state.json").c_str(),
                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    auto text = detail::read(file.get(), 4096);
    if (!text) return std::nullopt;
    const auto json = nlohmann::json::parse(*text, nullptr, false);
    if (!json.is_object() || !json.contains("version") || json["version"] != 1 ||
        !json.contains("owner") || !json["owner"].is_string() ||
        json["owner"].get<std::string>() != *owner ||
        !json.contains("firmware") || !json.contains("enabled") ||
        !json["enabled"].is_boolean() ||
        !json.contains("BIOSInventoryTransferComplete") ||
        !json["BIOSInventoryTransferComplete"].is_boolean() ||
        !json.contains("transferGeneration") ||
        !json["transferGeneration"].is_string()) return std::nullopt;
    State state;
    state.owner = *owner;
    state.enabled = json["enabled"].get<bool>();
    state.biosInventoryTransferComplete =
        json["BIOSInventoryTransferComplete"].get<bool>();
    state.transferGeneration = json["transferGeneration"].get<std::string>();
    if ((!state.transferGeneration.empty() &&
         !detail::isHex(state.transferGeneration, 32)) ||
        !detail::decode(json["firmware"], state.firmware)) return std::nullopt;
    // Reject a reader racing the replacement of the owner process/epoch.
    auto after = detail::read(lock.get(), 32);
    if (!after || *after != *owner) return std::nullopt;
    if (::flock(lock.get(), LOCK_SH | LOCK_NB) == 0) return std::nullopt;
    if (errno != EWOULDBLOCK && errno != EAGAIN) return std::nullopt;
    return state;
}

class Store
{
  public:
    explicit Store(std::string path = directory) : path(std::move(path)) {}
    ~Store()
    {
        if (lock >= 0) ::close(lock);
    }
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    bool initialize()
    {
        if (lock >= 0) return false;
        if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return false;
        if (!detail::safeDirectory(path)) return false;
        lock = ::open((path + "/owner.lock").c_str(),
                      O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (!detail::safeFile(lock) ||
            ::flock(lock, LOCK_EX | LOCK_NB) != 0)
        {
            if (lock >= 0) ::close(lock);
            lock = -1;
            return false;
        }
        auto owner = detail::randomId();
        if (!owner || ::ftruncate(lock, 0) != 0 ||
            !detail::write(lock, *owner))
        {
            ::close(lock);
            lock = -1;
            return false;
        }
        current.owner = std::move(*owner);
        return publish(State{});
    }

    const State& state() const { return current; }

    bool publish(State next)
    {
        if (lock < 0 || !detail::safeDirectory(path)) return false;
        next.owner = current.owner;
        const nlohmann::json json{
            {"version", 1}, {"owner", next.owner},
            {"firmware", detail::encode(next.firmware)},
            {"enabled", next.enabled},
            {"BIOSInventoryTransferComplete", next.biosInventoryTransferComplete},
            {"transferGeneration", next.transferGeneration}};
        const std::string temporary = path + "/.state.json.new";
        // Only the exclusive lifetime-lock owner may publish this file.
        ::unlink(temporary.c_str());
        detail::Fd file(::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL |
                              O_CLOEXEC | O_NOFOLLOW, 0600));
        if (file.get() < 0 || !detail::write(file.get(), json.dump()) ||
            ::rename(temporary.c_str(), (path + "/state.json").c_str()) != 0)
        {
            ::unlink(temporary.c_str());
            ::unlink((path + "/state.json").c_str());
            current.firmware.reset();
            current.enabled = false;
            return false;
        }
        current = std::move(next);
        return true;
    }

  private:
    std::string path;
    int lock = -1;
    State current;
};
} // namespace mc12::hostif
