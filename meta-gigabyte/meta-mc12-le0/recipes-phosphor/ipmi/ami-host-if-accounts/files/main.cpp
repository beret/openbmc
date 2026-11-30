// SPDX-License-Identifier: Apache-2.0
//
// AMI host-interface credentials for the Gigabyte MC12-LE0.
//
// The BIOS gates its Redfish host interface on NetFn 0x32 command 0x3D and
// obtains a firmware account with command 0x5D. These are plain NetFn 0x32
// requests, not NetFn 0x2E OEM requests and not DMTF NetFn 0x2C bootstrap
// requests. Passwords are returned only in the IPMI reply and are never logged.
//
// The accounts deliberately use priv-operator rather than stock's
// Administrator role. bmcweb does not yet restrict these local accounts to the
// RNDIS host interface: a bmcweb host-interface-only auth check or a usb0
// network restriction is still required before the credentials are isolated
// from the LAN. HostAutoOS is therefore opt-in with MC12_HOST_IF_OS=1.
//
// Accounts are removed on explicit teardown, host reset/shutdown transitions,
// and ipmid startup (which cleans up after an ipmid service restart).

#include <ipmid/api-types.hpp>
#include <ipmid/api.hpp>
#include <ipmid/handler.hpp>

#include <phosphor-logging/lg2.hpp>

#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/exception.hpp>
#include <sdbusplus/message.hpp>

#include <pwd.h>
#include <sys/random.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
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
constexpr const char* userManagerInterface =
    "xyz.openbmc_project.User.Manager";
constexpr const char* userAttributesInterface =
    "xyz.openbmc_project.User.Attributes";
constexpr const char* propertiesInterface = "org.freedesktop.DBus.Properties";
constexpr const char* deleteInterface = "xyz.openbmc_project.Object.Delete";
constexpr const char* userTypeInternal =
    "xyz.openbmc_project.User.Manager.UserType.Internal";

constexpr const char* hostStatePath = "/xyz/openbmc_project/state/host0";
constexpr const char* hostStateInterface = "xyz.openbmc_project.State.Host";
constexpr const char* hostStateRunning =
    "xyz.openbmc_project.State.Host.HostState.Running";

constexpr uint64_t dbusTimeoutUs = 5'000'000;
std::mutex accountMutex;

int runCommand(const std::vector<std::string>& args)
{
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args)
    {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid == -1)
    {
        return -1;
    }
    if (pid == 0)
    {
        execv(argv[0], argv.data());
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) == -1)
    {
        if (errno != EINTR)
        {
            return -1;
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        lg2::error("ami-host-if-accounts: command {PATH} failed",
                   "PATH", args.front());
        return -1;
    }
    return 0;
}

bool userExists(const std::string& username)
{
    long size = sysconf(_SC_GETPW_R_SIZE_MAX);
    if (size < 0)
    {
        size = 16384;
    }
    std::vector<char> buffer(static_cast<size_t>(size));
    struct passwd pwd
    {};
    struct passwd* result = nullptr;
    return getpwnam_r(username.c_str(), &pwd, buffer.data(), buffer.size(),
                      &result) == 0 &&
           result != nullptr;
}

template <typename T>
void setUserProperty(sdbusplus::bus_t& bus, const std::string& path,
                     const char* property, const T& value)
{
    auto method = bus.new_method_call(userManagerService, path.c_str(),
                                      propertiesInterface, "Set");
    method.append(userAttributesInterface, property, std::variant<T>(value));
    bus.call(method, dbusTimeoutUs);
}

template <typename T>
T getUserProperty(sdbusplus::bus_t& bus, const std::string& path,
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

void configureDbusAccount(sdbusplus::bus_t& bus, const std::string& username)
{
    const std::string path = std::string(userManagerPath) + "/" + username;
    // These properties are constant for local users. Refuse to take over a
    // same-named LDAP/remote account if one was provisioned out of band.
    if (getUserProperty<bool>(bus, path, "RemoteUser") ||
        getUserProperty<std::string>(bus, path, "UserType") != userTypeInternal)
    {
        throw std::runtime_error("host-interface account is not internal");
    }

    setUserProperty(bus, path, "UserPrivilege", std::string("priv-operator"));
    setUserProperty(bus, path, "UserGroups",
                    std::vector<std::string>{"redfish"});
    setUserProperty(bus, path, "UserEnabled", true);
    // This user-manager permits forcing expiry but rejects clearing this
    // property. chpasswd below clears password expiry when setting the secret.
}

int configureSystemAccount(const std::string& username, bool exists)
{
    if (!exists)
    {
        return runCommand({"/usr/sbin/useradd", username, "-G",
                           "redfish,priv-operator", "-m", "-N", "-s",
                           "/sbin/nologin", "-e", ""});
    }
    return runCommand({"/usr/sbin/usermod", username, "-G",
                       "redfish,priv-operator", "-s", "/sbin/nologin", "-e",
                       ""});
}

bool setPassword(const std::string& username, const std::string& password)
{
    int pipefd[2];
    if (pipe(pipefd) == -1)
    {
        return false;
    }

    pid_t pid = fork();
    if (pid == -1)
    {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0)
    {
        close(pipefd[1]);
        if (dup2(pipefd[0], STDIN_FILENO) == -1)
        {
            _exit(127);
        }
        close(pipefd[0]);
        execl("/usr/sbin/chpasswd", "chpasswd", static_cast<char*>(nullptr));
        _exit(127);
    }

    close(pipefd[0]);
    std::string input = username + ":" + password + "\n";
    size_t offset = 0;
    bool wrote = true;
    while (offset < input.size())
    {
        ssize_t count = write(pipefd[1], input.data() + offset,
                              input.size() - offset);
        if (count > 0)
        {
            offset += static_cast<size_t>(count);
        }
        else if (count == -1 && errno == EINTR)
        {
            continue;
        }
        else
        {
            wrote = false;
            break;
        }
    }
    close(pipefd[1]);
    std::fill(input.begin(), input.end(), '\0');

    int status = 0;
    while (waitpid(pid, &status, 0) == -1)
    {
        if (errno != EINTR)
        {
            return false;
        }
    }
    return wrote && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool deleteAccount(const std::string& username)
{
    if (!userExists(username))
    {
        return true;
    }

    try
    {
        sdbusplus::bus_t bus(ipmid_get_sd_bus_connection());
        const std::string path = std::string(userManagerPath) + "/" + username;
        // This user-manager revision has Object.Delete on the user object,
        // not Manager.DeleteUser. There is no Manager.SetPassword either.
        auto method = bus.new_method_call(userManagerService, path.c_str(),
                                          deleteInterface, "Delete");
        bus.call(method, dbusTimeoutUs);
        if (!userExists(username))
        {
            return true;
        }
    }
    catch (const std::exception& e)
    {
        lg2::warning("ami-host-if-accounts: D-Bus delete for {USER} failed: "
                     "{ERR}; using userdel",
                     "USER", username, "ERR", e.what());
    }

    return runCommand({"/usr/sbin/userdel", username, "-r", "-f"}) == 0;
}

bool provisionAccount(const std::string& username,
                      const std::string& password)
{
    const bool existed = userExists(username);
    bool dbusConfigured = false;
    try
    {
        sdbusplus::bus_t bus(ipmid_get_sd_bus_connection());
        if (!existed)
        {
            auto method = bus.new_method_call(userManagerService,
                                              userManagerPath,
                                              userManagerInterface, "CreateUser");
            method.append(username, std::vector<std::string>{"redfish"},
                          std::string("priv-operator"), true);
            bus.call(method, dbusTimeoutUs);
        }
        configureDbusAccount(bus, username);
        dbusConfigured = true;
    }
    catch (const std::exception& e)
    {
        lg2::warning("ami-host-if-accounts: D-Bus provisioning for {USER} "
                     "failed: {ERR}; using shadow tools",
                     "USER", username, "ERR", e.what());
    }

    // Never bypass the ownership/type checks for an existing account.
    if (!dbusConfigured && existed)
    {
        return false;
    }

    if (!dbusConfigured &&
        configureSystemAccount(username, userExists(username)) != 0)
    {
        return false;
    }

    if (!setPassword(username, password))
    {
        lg2::error("ami-host-if-accounts: cannot set password for {USER}",
                   "USER", username);
        if (!existed)
        {
            deleteAccount(username);
        }
        return false;
    }
    return true;
}

bool teardownAccounts()
{
    bool ok = deleteAccount(hostAutoFw);
    if (!deleteAccount(hostAutoOs))
    {
        ok = false;
    }
    return ok;
}

bool generatePassword(std::string& password)
{
    static constexpr char alphabet[] =
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    static constexpr size_t alphabetSize = sizeof(alphabet) - 1;
    static constexpr uint8_t unbiasedLimit =
        static_cast<uint8_t>(256 - (256 % alphabetSize));

    std::array<uint8_t, passwordLength> random{};
    size_t offset = 0;
    while (offset < random.size())
    {
        ssize_t count = getrandom(random.data() + offset,
                                  random.size() - offset, 0);
        if (count > 0)
        {
            offset += static_cast<size_t>(count);
        }
        else if (count == -1 && errno == EINTR)
        {
            continue;
        }
        else
        {
            return false;
        }
    }

    password.clear();
    password.reserve(passwordLength);
    for (uint8_t value : random)
    {
        // Rejection sampling avoids modulo bias. Regenerate only the rare
        // rejected byte instead of discarding the whole random block.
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
        password.push_back(alphabet[value % alphabetSize]);
    }
    return true;
}

ipmi::RspType<std::vector<uint8_t>> handleGetBmcInterfaceStatus()
{
    return ipmi::responseSuccess(std::vector<uint8_t>{0x07, 0x07, 0x07});
}

bool hostAutoOsEnabled()
{
    const char* enabled = getenv("MC12_HOST_IF_OS");
    return enabled != nullptr && strcmp(enabled, "1") == 0;
}

ipmi::RspType<std::vector<uint8_t>> handleGeneratePassword(uint8_t mode)
{
    if (mode == modeHostAutoOs && !hostAutoOsEnabled())
    {
        return ipmi::responseInvalidCommand(); // 0xC1, as the BIOS expects.
    }

    if (mode == modeTeardownFw || mode == modeTeardownOs)
    {
        std::lock_guard<std::mutex> lock(accountMutex);
        const char* account =
            mode == modeTeardownFw ? hostAutoFw : hostAutoOs;
        if (!deleteAccount(account))
        {
            return ipmi::responseUnspecifiedError();
        }
        return ipmi::responseSuccess();
    }

    if (mode != modeHostAutoFw && mode != modeHostAutoOs)
    {
        return ipmi::responseInvalidFieldRequest();
    }

    const char* account = mode == modeHostAutoFw ? hostAutoFw : hostAutoOs;
    std::string password;
    if (!generatePassword(password))
    {
        lg2::error("ami-host-if-accounts: random password generation failed");
        return ipmi::responseUnspecifiedError();
    }

    {
        std::lock_guard<std::mutex> lock(accountMutex);
        if (!provisionAccount(account, password))
        {
            return ipmi::responseUnspecifiedError();
        }
    }

    const std::string username(account);
    std::vector<uint8_t> reply;
    reply.reserve(2 + username.size() + password.size());
    reply.push_back(static_cast<uint8_t>(username.size()));
    reply.push_back(static_cast<uint8_t>(password.size()));
    reply.insert(reply.end(), username.begin(), username.end());
    reply.insert(reply.end(), password.begin(), password.end());
    return ipmi::responseSuccess(std::move(reply));
}

void hostStateChanged(sdbusplus::message_t& message)
{
    try
    {
        std::string interfaceName;
        std::map<std::string, std::variant<std::string>> changed;
        std::vector<std::string> invalidated;
        message.read(interfaceName, changed, invalidated);

        bool teardown = false;
        auto state = changed.find("CurrentHostState");
        if (state != changed.end() &&
            std::get<std::string>(state->second) != hostStateRunning)
        {
            teardown = true;
        }
        auto transition = changed.find("RequestedHostTransition");
        if (transition != changed.end() &&
            std::get<std::string>(transition->second).ends_with("Reboot"))
        {
            teardown = true;
        }
        if (teardown)
        {
            // A synchronous user-manager call can dispatch D-Bus matches.
            // Queue the work instead of recursively taking accountMutex or
            // forking from inside the D-Bus callback.
            post_work([] {
                std::lock_guard<std::mutex> lock(accountMutex);
                teardownAccounts();
            });
        }
    }
    catch (const std::exception& e)
    {
        lg2::error("ami-host-if-accounts: host state processing failed: {ERR}",
                   "ERR", e.what());
    }
}

void registerAmiHostIfAccounts() __attribute__((constructor));

void registerAmiHostIfAccounts()
{
    // KCS is session-less and executes at Admin. Admin also keeps network
    // User/Operator sessions from creating or retrieving these credentials.
    ipmi::registerHandler(ipmi::prioOemBase, netFnAmi,
                          cmdGetBmcInterfaceStatus, ipmi::Privilege::Admin,
                          handleGetBmcInterfaceStatus);
    ipmi::registerHandler(ipmi::prioOemBase, netFnAmi, cmdGeneratePassword,
                          ipmi::Privilege::Admin, handleGeneratePassword);

    post_work([] {
        static sdbusplus::bus::match_t hostStateMatch(
            *getSdBus(),
            sdbusplus::bus::match::rules::propertiesChanged(
                hostStatePath, hostStateInterface),
            hostStateChanged);

        std::lock_guard<std::mutex> lock(accountMutex);
        teardownAccounts();
    });

    lg2::info("ami-host-if-accounts: registered NetFn 0x32 0x3D/0x5D "
              "handlers; HostAutoOS={OS}",
              "OS", hostAutoOsEnabled() ? "enabled" : "disabled");
}

} // namespace
