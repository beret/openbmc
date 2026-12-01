// SPDX-License-Identifier: Apache-2.0
//
// AMI automatic BIOS-access credentials for the Gigabyte MC12-LE0. NetFn 0x32
// commands 0x3D/0x5D retain the stock wire format, but credentials exist only
// as salted verifiers in the lifetime-locked RAM store. Plaintext passwords
// are returned only in the IPMI reply and are never logged.
//
// Agent/generator: Oh My Pi harness, model openrouter/openai/gpt-6.1-sol.

#include <boost/system/error_code.hpp>
#include <ipmid/api-types.hpp>
#include <ipmid/api.hpp>
#include <ipmid/handler.hpp>
#include <boost/asio/spawn.hpp>
#include <mc12/host_interface.hpp>
#include <openssl/crypto.h>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/message.hpp>

#include <pwd.h>
#include <sys/random.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <exception>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace
{

constexpr ipmi::NetFn netFnAmi = 0x32;
constexpr ipmi::Cmd cmdGetBmcInterfaceStatus = 0x3D;
constexpr ipmi::Cmd cmdGeneratePassword = 0x5D;

constexpr uint8_t modeHostAutoFw = 0x01;
constexpr uint8_t modeHostAutoOs = 0x02;
constexpr uint8_t modeTeardownFw = 0x04;
constexpr uint8_t modeTeardownOs = 0x08;
constexpr const char* hostAutoFw = "HostAutoFW";
constexpr const char* hostAutoOs = "HostAutoOS";
constexpr size_t passwordLength = 12;

constexpr const char* userManagerService = "xyz.openbmc_project.User.Manager";
constexpr const char* userManagerPath = "/xyz/openbmc_project/user";
constexpr const char* userAttributesInterface =
    "xyz.openbmc_project.User.Attributes";
constexpr const char* propertiesInterface = "org.freedesktop.DBus.Properties";
constexpr const char* deleteInterface = "xyz.openbmc_project.Object.Delete";
constexpr const char* userTypeInternal =
    "xyz.openbmc_project.User.Manager.UserType.Internal";
constexpr uint64_t dbusTimeoutUs = 5'000'000;

constexpr const char* hostStatePath = "/xyz/openbmc_project/state/host0";
constexpr const char* hostStateInterface = "xyz.openbmc_project.State.Host";
constexpr const char* hostStateRunning =
    "xyz.openbmc_project.State.Host.HostState.Running";
constexpr const char* hostInterfacePath =
    "/xyz/openbmc_project/mc12/host_interface";
constexpr const char* hostInterfaceName =
    "xyz.openbmc_project.MC12.HostInterface";
constexpr const char* settingsService = "xyz.openbmc_project.Settings";
constexpr const char* biosAccessPath =
    "/xyz/openbmc_project/control/host0/automatic_bios_access";
constexpr const char* biosAccessInterface =
    "xyz.openbmc_project.Object.Enable";

struct Owner
{
    mc12::hostif::Store store;
    std::mutex mutex;
    bool ready = false;
    uint64_t policyRevision = 0;
};

Owner& owner()
{
    static Owner instance;
    return instance;
}

// Call with the owner mutex held. A failed publication invalidates all
// credentials; do not issue any more until ipmid has restarted cleanly.
bool publishState(mc12::hostif::State next)
{
    Owner& current = owner();
    if (!current.store.publish(std::move(next)))
    {
        current.ready = false;
        lg2::error("ami-host-if-accounts: RAM credential publication failed");
        return false;
    }
    return true;
}

// Call with the owner mutex held. Policy loss and disablement revoke the
// active generation and its handshake before any asynchronous refresh.
bool applyPolicy(bool enabled)
{
    Owner& current = owner();
    mc12::hostif::State next = current.store.state();
    next.enabled = enabled;
    if (!enabled)
    {
        next.firmware.reset();
        next.transferGeneration.clear();
        next.biosInventoryTransferComplete = true;
    }
    return publishState(std::move(next));
}

void refreshPolicy(bool requestRead = true)
{
    Owner& current = owner();
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(current.mutex);
        if (!current.ready)
        {
            return;
        }
        revision = ++current.policyRevision;
        if (!applyPolicy(false) || !requestRead)
        {
            return;
        }
    }
    try
    {
        getSdBus()->async_method_call(
            [revision](const boost::system::error_code& error,
                       const std::variant<bool>& value) {
                Owner& current = owner();
                std::lock_guard<std::mutex> lock(current.mutex);
                if (!current.ready || current.policyRevision != revision)
                {
                    return;
                }
                if (error)
                {
                    lg2::error("ami-host-if-accounts: automatic BIOS access "
                               "policy unavailable: {ERR}",
                               "ERR", error.message());
                    return;
                }
                applyPolicy(std::get<bool>(value));
            },
            settingsService, biosAccessPath, propertiesInterface, "Get",
            biosAccessInterface, "Enabled");
    }
    catch (const std::exception& e)
    {
        lg2::error("ami-host-if-accounts: BIOS policy refresh failed: {ERR}",
                   "ERR", e.what());
    }
}

bool refreshPolicyAndWait(boost::asio::yield_context yield)
{
    Owner& current = owner();
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(current.mutex);
        if (!current.ready)
        {
            return false;
        }
        revision = ++current.policyRevision;
    }
    try
    {
        boost::system::error_code error;
        const auto value = getSdBus()->yield_method_call<std::variant<bool>>(
            yield, error, settingsService, biosAccessPath,
            propertiesInterface, "Get", biosAccessInterface, "Enabled");
        if (error)
        {
            refreshPolicy(false);
            lg2::error("ami-host-if-accounts: acknowledged BIOS policy refresh "
                       "failed: {ERR}", "ERR", error.message());
            return false;
        }
        std::lock_guard<std::mutex> lock(current.mutex);
        if (!current.ready || current.policyRevision != revision)
        {
            return false;
        }
        return applyPolicy(std::get<bool>(value));
    }
    catch (const std::exception& e)
    {
        refreshPolicy(false);
        lg2::error("ami-host-if-accounts: acknowledged BIOS policy refresh "
                   "failed: {ERR}", "ERR", e.what());
        return false;
    }
}

void biosAccessPolicyChanged(sdbusplus::message_t& message)
{
    try
    {
        std::string interfaceName;
        std::map<std::string, std::variant<bool>> changed;
        std::vector<std::string> invalidated;
        message.read(interfaceName, changed, invalidated);
        if (interfaceName != biosAccessInterface)
        {
            return;
        }
        const auto enabled = changed.find("Enabled");
        if (enabled != changed.end())
        {
            Owner& current = owner();
            std::lock_guard<std::mutex> lock(current.mutex);
            if (current.ready)
            {
                ++current.policyRevision;
                applyPolicy(std::get<bool>(enabled->second));
            }
        }
        else if (std::find(invalidated.begin(), invalidated.end(), "Enabled") !=
                 invalidated.end())
        {
            refreshPolicy();
        }
    }
    catch (const std::exception& e)
    {
        refreshPolicy(false);
        lg2::error("ami-host-if-accounts: BIOS policy signal failed: {ERR}",
                   "ERR", e.what());
    }
}

void settingsOwnerChanged(sdbusplus::message_t& message)
{
    try
    {
        std::string name;
        std::string previousOwner;
        std::string newOwner;
        message.read(name, previousOwner, newOwner);
        if (name == settingsService)
        {
            refreshPolicy(!newOwner.empty());
        }
    }
    catch (const std::exception& e)
    {
        refreshPolicy(false);
        lg2::error("ami-host-if-accounts: settings owner signal failed: {ERR}",
                   "ERR", e.what());
    }
}

enum class AccountPresence
{
    absent,
    present,
    error,
};

AccountPresence accountPresence(const char* username)
{
    std::array<char, 16384> buffer{};
    struct passwd pwd{};
    struct passwd* result = nullptr;
    const int error = getpwnam_r(username, &pwd, buffer.data(), buffer.size(),
                               &result);
    if (error != 0)
    {
        return AccountPresence::error;
    }
    return result == nullptr ? AccountPresence::absent : AccountPresence::present;
}

template <typename T>
T getLegacyUserProperty(sdbusplus::bus_t& bus, const std::string& path,
                        const char* property)
{
    auto method = bus.new_method_call(userManagerService, path.c_str(),
                                      propertiesInterface, "Get");
    method.append(userAttributesInterface, property);
    auto reply = bus.call(method, dbusTimeoutUs);
    std::variant<T> value;
    reply.read(value);
    return std::get<T>(value);
}

// This is startup-only migration, never an account-provisioning fallback.
// Only the two reserved local/Internal users may be deleted. Any lookup,
// ownership, or deletion failure leaves RAM authentication disabled.
bool removeLegacyAccount(sdbusplus::bus_t& bus, const char* username)
{
    const AccountPresence presence = accountPresence(username);
    if (presence == AccountPresence::absent)
    {
        return true;
    }
    if (presence != AccountPresence::present)
    {
        lg2::error("ami-host-if-accounts: legacy lookup failed for {USER}",
                   "USER", username);
        return false;
    }

    try
    {
        const std::string path = std::string(userManagerPath) + "/" + username;
        if (getLegacyUserProperty<bool>(bus, path, "RemoteUser") ||
            getLegacyUserProperty<std::string>(bus, path, "UserType") !=
                userTypeInternal)
        {
            lg2::error("ami-host-if-accounts: refusing nonlocal/Internal legacy "
                       "account {USER}", "USER", username);
            return false;
        }
        auto method = bus.new_method_call(userManagerService, path.c_str(),
                                          deleteInterface, "Delete");
        bus.call(method, dbusTimeoutUs);
        if (accountPresence(username) == AccountPresence::absent)
        {
            return true;
        }
    }
    catch (const std::exception& e)
    {
        lg2::error("ami-host-if-accounts: legacy cleanup for {USER} failed: "
                   "{ERR}", "USER", username, "ERR", e.what());
        return false;
    }
    lg2::error("ami-host-if-accounts: legacy account {USER} remains after "
               "D-Bus deletion", "USER", username);
    return false;
}

struct Password
{
    std::array<char, passwordLength> bytes{};

    Password() = default;
    Password(const Password&) = delete;
    Password& operator=(const Password&) = delete;

    ~Password()
    {
        OPENSSL_cleanse(bytes.data(), bytes.size());
    }
};

bool generatePassword(Password& password)
{
    static constexpr std::string_view alphabet =
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    static constexpr uint8_t unbiasedLimit =
        static_cast<uint8_t>(256 - (256 % alphabet.size()));

    size_t offset = 0;
    while (offset < password.bytes.size())
    {
        const ssize_t count = getrandom(password.bytes.data() + offset,
                                        password.bytes.size() - offset, 0);
        if (count > 0)
        {
            offset += static_cast<size_t>(count);
        }
        else if (count != -1 || errno != EINTR)
        {
            return false;
        }
    }

    for (char& byte : password.bytes)
    {
        uint8_t value = static_cast<uint8_t>(byte);
        while (value >= unbiasedLimit)
        {
            ssize_t count;
            do
            {
                count = getrandom(&value, sizeof(value), 0);
            } while (count == -1 && errno == EINTR);
            if (count != static_cast<ssize_t>(sizeof(value)))
            {
                return false;
            }
        }
        byte = alphabet[value % alphabet.size()];
    }
    return true;
}

ipmi::RspType<std::vector<uint8_t>> handleGetBmcInterfaceStatus(
    uint8_t version, uint8_t reserved, uint8_t interfaceIndex)
{
    if (version != 0x01 || reserved != 0x00 || interfaceIndex >= 0x08)
    {
        return ipmi::responseInvalidFieldRequest();
    }
    Owner& current = owner();
    std::lock_guard<std::mutex> lock(current.mutex);
    if (!current.ready || !current.store.state().enabled)
    {
        return ipmi::responseSuccess(std::vector<uint8_t>{0x00, 0x00, 0x00});
    }
    return ipmi::responseSuccess(std::vector<uint8_t>{0x07, 0x07, 0x07});
}

ipmi::RspType<std::vector<uint8_t>> handleGeneratePassword(uint8_t mode)
{
    if (mode == modeHostAutoOs || mode == modeTeardownOs)
    {
        return ipmi::responseInvalidCommand();
    }
    if (mode != modeHostAutoFw && mode != modeTeardownFw)
    {
        return ipmi::responseInvalidFieldRequest();
    }

    Owner& current = owner();
    std::lock_guard<std::mutex> lock(current.mutex);
    if (!current.ready)
    {
        return ipmi::responseUnspecifiedError();
    }

    mc12::hostif::State next = current.store.state();
    if (mode == modeTeardownFw)
    {
        next.firmware.reset();
        next.biosInventoryTransferComplete = true;
        if (!publishState(std::move(next)))
        {
            return ipmi::responseUnspecifiedError();
        }
        return ipmi::responseSuccess();
    }

    if (!next.enabled)
    {
        return ipmi::responseCommandNotAvailable();
    }

    Password password;
    if (!generatePassword(password))
    {
        lg2::error("ami-host-if-accounts: random password generation failed");
        return ipmi::responseUnspecifiedError();
    }
    auto credential = mc12::hostif::makeCredential(
        std::string_view(password.bytes.data(), password.bytes.size()));
    if (!credential)
    {
        lg2::error("ami-host-if-accounts: salted verifier generation failed");
        return ipmi::responseUnspecifiedError();
    }

    next.transferGeneration = credential->generation;
    next.biosInventoryTransferComplete = false;
    next.firmware = std::move(*credential);

    const std::string_view username = hostAutoFw;
    std::vector<uint8_t> reply;
    reply.reserve(2 + username.size() + password.bytes.size());
    reply.push_back(static_cast<uint8_t>(username.size()));
    reply.push_back(static_cast<uint8_t>(password.bytes.size()));
    reply.insert(reply.end(), username.begin(), username.end());
    reply.insert(reply.end(), password.bytes.begin(), password.bytes.end());
    if (!publishState(std::move(next)))
    {
        OPENSSL_cleanse(reply.data(), reply.size());
        return ipmi::responseUnspecifiedError();
    }
    return ipmi::responseSuccess(std::move(reply));
}

bool setInventoryTransferComplete(bool complete,
                                  const std::string& expectedGeneration)
{
    Owner& current = owner();
    std::lock_guard<std::mutex> lock(current.mutex);
    if (!current.ready || expectedGeneration.empty())
    {
        return false;
    }
    const mc12::hostif::State& state = current.store.state();
    if (!state.enabled || !state.firmware ||
        state.transferGeneration != expectedGeneration ||
        state.firmware->generation != expectedGeneration)
    {
        return false;
    }
    mc12::hostif::State next = state;
    next.biosInventoryTransferComplete = complete;
    return publishState(std::move(next));
}

void teardownCredentials()
{
    Owner& current = owner();
    std::lock_guard<std::mutex> lock(current.mutex);
    if (current.ready)
    {
        mc12::hostif::State next = current.store.state();
        next.firmware.reset();
        next.transferGeneration.clear();
        next.biosInventoryTransferComplete = true;
        publishState(std::move(next));
    }
}

void hostStateChanged(sdbusplus::message_t& message)
{
    try
    {
        std::string interfaceName;
        std::map<std::string,
                 std::variant<std::string, std::vector<std::string>>> changed;
        std::vector<std::string> invalidated;
        message.read(interfaceName, changed, invalidated);
        if (interfaceName != hostStateInterface)
        {
            return;
        }

        bool teardown =
            std::find(invalidated.begin(), invalidated.end(),
                      "CurrentHostState") != invalidated.end() ||
            std::find(invalidated.begin(), invalidated.end(),
                      "RequestedHostTransition") != invalidated.end();
        const auto state = changed.find("CurrentHostState");
        if (state != changed.end())
        {
            const auto* value = std::get_if<std::string>(&state->second);
            teardown |= value == nullptr || *value != hostStateRunning;
        }
        const auto transition = changed.find("RequestedHostTransition");
        if (transition != changed.end())
        {
            const auto* value = std::get_if<std::string>(&transition->second);
            teardown |= value == nullptr || value->ends_with(".Off") ||
                        value->ends_with("Reboot");
        }
        if (teardown)
        {
            // RAM publication performs no D-Bus calls and cannot recursively
            // dispatch another match while the owner mutex is held.
            teardownCredentials();
        }
    }
    catch (const std::exception& e)
    {
        teardownCredentials();
        lg2::error("ami-host-if-accounts: host state processing failed: {ERR}",
                   "ERR", e.what());
    }
}

void initializeOwner()
{
    Owner& current = owner();
    try
    {
        // Invalidate the previous epoch before attempting legacy migration.
        // Until all startup work succeeds no handler can issue credentials.
        {
            std::lock_guard<std::mutex> lock(current.mutex);
            if (!current.store.initialize())
            {
                lg2::error("ami-host-if-accounts: RAM credential store unavailable");
                return;
            }
        }
        const auto bus = getSdBus();
        const bool firmwareClean = removeLegacyAccount(*bus, hostAutoFw);
        const bool osClean = removeLegacyAccount(*bus, hostAutoOs);
        if (!firmwareClean || !osClean)
        {
            lg2::error("ami-host-if-accounts: legacy migration failed; RAM "
                       "authentication disabled");
            return;
        }

        static sdbusplus::bus::match_t hostStateMatch(
            *bus,
            sdbusplus::bus::match::rules::propertiesChanged(
                hostStatePath, hostStateInterface),
            hostStateChanged);
        static sdbusplus::bus::match_t biosAccessMatch(
            *bus,
            sdbusplus::bus::match::rules::propertiesChanged(
                biosAccessPath, biosAccessInterface) +
                sdbusplus::bus::match::rules::sender(settingsService),
            biosAccessPolicyChanged);
        static sdbusplus::bus::match_t settingsOwnerMatch(
            *bus,
            "type='signal',sender='org.freedesktop.DBus',"
            "path='/org/freedesktop/DBus',"
            "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
            "arg0='xyz.openbmc_project.Settings'",
            settingsOwnerChanged);
        // Reuse ipmid's existing connection/name, without adding a second
        // ObjectManager at the daemon's root.
        static sdbusplus::asio::object_server server(bus, true);
        const auto interface =
            server.add_interface(hostInterfacePath, hostInterfaceName);
        if (!interface->register_method("SetInventoryTransferComplete",
                                        setInventoryTransferComplete) ||
            !interface->register_method("RefreshPolicy", refreshPolicyAndWait) ||
            !interface->initialize())
        {
            lg2::error("ami-host-if-accounts: inventory completion method "
                       "registration failed");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(current.mutex);
            current.ready = true;
        }
        refreshPolicy();
    }
    catch (const std::exception& e)
    {
        lg2::error("ami-host-if-accounts: RAM owner startup failed: {ERR}",
                   "ERR", e.what());
    }
}

void registerAmiHostIfAccounts() __attribute__((constructor));

void registerAmiHostIfAccounts()
{
    // KCS is session-less and executes at Admin. Network User/Operator
    // sessions must not be able to create or retrieve bootstrap credentials.
    ipmi::registerHandler(ipmi::prioOemBase, netFnAmi,
                          cmdGetBmcInterfaceStatus, ipmi::Privilege::Admin,
                          handleGetBmcInterfaceStatus);
    ipmi::registerHandler(ipmi::prioOemBase, netFnAmi, cmdGeneratePassword,
                          ipmi::Privilege::Admin, handleGeneratePassword);
    post_work(initializeOwner);

    lg2::info("ami-host-if-accounts: registered BIOS-only RAM NetFn 0x32 "
              "0x3D/0x5D handlers");
}

} // namespace
