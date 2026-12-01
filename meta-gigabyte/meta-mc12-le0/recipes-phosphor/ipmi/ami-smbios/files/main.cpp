// SPDX-License-Identifier: Apache-2.0
//
// AMI SMBIOS transport for the Gigabyte MC12-LE0.
//
// The host BIOS does not use Intel's MDR v2 blob transport. It pushes its
// SMBIOS tables into a 16 MiB DRAM window below the VGA framebuffer
// (0x9e000000) and announces them on NetFn 0x2E under Gigabyte's IANA. This
// provider runs the stock SCU handshake that opens the host write path,
// answers the window-address query, and republishes the pushed tables to
// smbios-mdr through /var/lib/smbios/smbios2 and AgentSynchronizeData.
//
// The window is read through /dev/aspeed-lpc-ctrl, which the DTS points at the
// reserved carve-out, so STRICT_DEVMEM stays on. Only the SCU MMIO poke uses
// /dev/mem.
//
// This is the transport only. NetFn 0x32 (0x3D/0x5D) is deliberately not
// handled here: the BIOS host-interface account needs its own service user and
// review.

#include <ipmid/api.hpp>
#include <ipmid/api-types.hpp>
#include <ipmid/handler.hpp>
#include <ipmid/message.hpp>
#include <ipmid/message/types.hpp>

#include <phosphor-logging/lg2.hpp>

#include <sdbusplus/bus.hpp>
#include <sdbusplus/exception.hpp>
#include <sdbusplus/message.hpp>

#include <lzma.h>
#include <nlohmann/json.hpp>
#include <mc12/host_interface.hpp>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace
{

// The two OEM IANAs the MC12-LE0's BIOS addresses us with on NetFn 0x2E. The
// framework packs the 3 wire bytes little-endian:
//
//   host sends 0A 3C 00  ->  0x003C0A   every command except 0xCC
//   host sends 5E 2B 00  ->  0x002B5E   the 0xCC entries
constexpr ipmi::Iana ianaInventory = 0x003C0A;
constexpr ipmi::Iana ianaSecondary = 0x002B5E;

// Command numbers observed from the host BIOS on NetFn 0x2E.
constexpr uint8_t cmdAmiAllocateMemory = 0x20;
constexpr uint8_t cmdAmiFreeMemory = 0x21;
constexpr uint8_t cmdAmiReadMemory = 0x30;
constexpr uint8_t cmdAmiCopyMemory = 0x32;
constexpr uint8_t cmdAmiCompareMemory = 0x33;
constexpr uint8_t cmdAmiAddExtendSelEntries = 0xCC;

// Bytes of IANA the framework consumes before dispatching to us.
constexpr size_t ianaBytes = 3;

// Gigabyte's netfn-0x2E handlers validate the exact request length and then
// copy request fields into fixed response offsets; the convention is an echo.
// Responses are not framed by this provider: ipmid prepends the IANA.
constexpr size_t maxEchoBytes = 64;

// COMPARE_MEMORY answer: 0x01 means "not equal". Answering "equal" risks the
// BIOS deciding the BMC already holds the dataset and skipping the push.
constexpr uint8_t compareNotEqual = 0x01;

// Shared-window opcodes, the first payload byte after the IANA.
constexpr uint8_t opSmbiosTransfer = 0x0B;
constexpr uint8_t opSmbiosTransferAlt = 0x13;
constexpr uint8_t opRedfishPost = 0x52;
constexpr uint8_t opSetWriteProtect = 0x24;
constexpr uint8_t opShmAddrQuery = 0x0A;
constexpr uint8_t opGetShmAddr = 0x50;
constexpr uint8_t opBmcEvent = 0x0D;
constexpr uint8_t opShmDataReq = 0x0C;

// Stock _SetShmDataReq_ walks 38 slots of 0x100 bytes in the shared window
// and writes 6 at slot+0 as the done marker, for every slot.
constexpr size_t shmSlotCount = 38;
constexpr size_t shmSlotBytes = 0x100;
constexpr uint32_t shmSlotDone = 6;

// The host-push window is a live device that the host may keep writing while
// we read; the driver maps it with pgprot_noncached.
constexpr const char* hostWindowDev = "/dev/aspeed-lpc-ctrl";
constexpr size_t hostWindowBytes = 16 * 1024 * 1024;

// The window base handed back in the GetShmAddr reply: the 16 MiB immediately
// below the host's VGA framebuffer, which is where stock's mem=480M derivation
// lands. Handing back the framebuffer address lets the VGA engine overwrite
// every SMBIOS push.
constexpr uint32_t shmWindowPhys = 0x9E000000u;

struct HostWindowMap
{
    int fd{-1};
    uint8_t* base{static_cast<uint8_t*>(MAP_FAILED)};
};

HostWindowMap& hostWindowMap()
{
    static HostWindowMap m;
    if (m.fd < 0)
    {
        m.fd = ::open(hostWindowDev, O_RDONLY | O_CLOEXEC);
        if (m.fd < 0)
        {
            return m;
        }
        m.base = static_cast<uint8_t*>(
            ::mmap(nullptr, hostWindowBytes, PROT_READ, MAP_SHARED, m.fd, 0));
        if (m.base == MAP_FAILED)
        {
            ::close(m.fd);
            m.fd = -1;
        }
    }
    return m;
}

// --- OpenBMC inventory bridge ------------------------------------------------
//
// The pushed bytes are an SMBIOS table set, usually a 32-bit '_SM_' entry
// point followed by the structure table. smbios-mdr only steps over the 64-bit
// '_SM3_' entry point, so re-emit the structure table behind a synthetic
// '_SM3_' entry point and hand it over through the door the IPMI blob handler
// uses: [MDRSMBIOSHeader][data] in /var/lib/smbios/smbios2, then
// AgentSynchronizeData on xyz.openbmc_project.Smbios.MDR_V2.
constexpr const char* smbiosTableDir = "/var/lib/smbios";
constexpr const char* smbiosTablePath = "/var/lib/smbios/smbios2";
constexpr const char* mdrV2Service = "xyz.openbmc_project.Smbios.MDR_V2";
constexpr const char* mdrV2Interface = "xyz.openbmc_project.Smbios.MDR_V2";
constexpr const char* mdrV2ObjectPath = "/xyz/openbmc_project/Smbios/MDR_V2";
constexpr uint8_t mdrDirVersion = 1;
constexpr uint8_t mdrTypeII = 2;
constexpr size_t smbiosTableStorageSize = 64 * 1024;
constexpr size_t smbiosEntryPoint30Len = 0x18;
constexpr uint64_t mdrSyncTimeoutUs = 5'000'000;

uint16_t rdLe16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t rdLe32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t rdLe64(const uint8_t* p)
{
    return static_cast<uint64_t>(rdLe32(p)) |
           (static_cast<uint64_t>(rdLe32(p + 4)) << 32);
}

void appendLe32(std::vector<uint8_t>& out, uint32_t value)
{
    for (uint32_t i = 0; i < 4; ++i)
    {
        out.push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

// Returns quietly on anything it does not recognise; the IPMI reply the BIOS
// is waiting for must not depend on the inventory daemon.
void publishSmbiosToInventory(const uint8_t* data, size_t len)
{
    if (data == nullptr || len < smbiosEntryPoint30Len)
    {
        return;
    }

    size_t ep = len;
    bool epIs64 = false;
    for (size_t i = 0; i + 5 <= len; ++i)
    {
        if (std::memcmp(data + i, "_SM3_", 5) == 0)
        {
            ep = i;
            epIs64 = true;
            break;
        }
    }
    if (ep == len)
    {
        for (size_t i = 0; i + 4 <= len; ++i)
        {
            if (std::memcmp(data + i, "_SM_", 4) == 0)
            {
                ep = i;
                break;
            }
        }
    }
    if (ep == len)
    {
        return;
    }

    size_t tableStart = 0;
    size_t tableLen = 0;
    uint8_t major = 3;
    uint8_t minor = 3;
    if (epIs64)
    {
        if (ep + 0x18 > len)
        {
            return;
        }
        // 64-bit entry point: structure table address at 0x10, version at 7/8.
        tableStart = ep + static_cast<size_t>(rdLe64(data + ep + 0x10));
        tableLen = len > tableStart ? len - tableStart : 0;
        major = data[ep + 7];
        minor = data[ep + 8];
    }
    else
    {
        if (ep + 0x1f > len)
        {
            return;
        }
        // 32-bit entry point: version at 6/7, entry point length at 5, and the
        // structure table length at 0x16. The table follows the entry point.
        const uint8_t epLen = data[ep + 5];
        tableStart = ep + (epLen >= 0x1f && epLen <= 0x20 ? epLen : 0x1f);
        tableLen = rdLe16(data + ep + 0x16);
        major = data[ep + 6];
        minor = data[ep + 7];
    }
    if (tableStart >= len || tableLen == 0)
    {
        return;
    }
    tableLen = std::min(tableLen, len - tableStart);
    tableLen =
        std::min(tableLen, smbiosTableStorageSize - smbiosEntryPoint30Len);
    if (major < 3)
    {
        // smbios-mdr only accepts 3.x, but the structure table is
        // version-independent for the types it reads.
        major = 3;
        minor = 3;
    }

    // Synthetic 64-bit entry point, so smbiosSkipEntryPoint() steps over it.
    std::vector<uint8_t> out(smbiosEntryPoint30Len, 0x00);
    std::memcpy(out.data(), "_SM3_", 5);
    out[6] = static_cast<uint8_t>(smbiosEntryPoint30Len);
    out[7] = major;
    out[8] = minor;
    out[9] = 0x01;
    out[10] = 0x01;
    constexpr uint32_t maxTableSize = 0x80000000u;
    constexpr uint64_t tableAddr = smbiosEntryPoint30Len;
    for (int i = 0; i < 4; ++i)
    {
        out[0x0c + i] = static_cast<uint8_t>(maxTableSize >> (8 * i));
    }
    for (int i = 0; i < 8; ++i)
    {
        out[0x10 + i] = static_cast<uint8_t>(tableAddr >> (8 * i));
    }
    out.insert(out.end(), data + tableStart, data + tableStart + tableLen);

    // The entry point's own 24 bytes must sum to zero mod 256.
    uint8_t sum = 0;
    for (size_t i = 0; i < smbiosEntryPoint30Len; ++i)
    {
        sum = static_cast<uint8_t>(sum + out[i]);
    }
    out[5] = static_cast<uint8_t>(0 - sum);

    if (::access(smbiosTableDir, F_OK) != 0)
    {
        (void)::mkdir(smbiosTableDir, 0755);
    }

    std::vector<uint8_t> file;
    file.reserve(sizeof(uint32_t) * 2 + sizeof(mdrDirVersion) +
                 sizeof(mdrTypeII) + out.size());
    file.push_back(mdrDirVersion);
    file.push_back(mdrTypeII);
    appendLe32(file, static_cast<uint32_t>(std::time(nullptr)));
    appendLe32(file, static_cast<uint32_t>(out.size()));
    file.insert(file.end(), out.begin(), out.end());

    const int fd = ::open(smbiosTablePath,
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        lg2::error("ami-smbios: cannot open {PATH}", "PATH", smbiosTablePath);
        return;
    }
    const ssize_t n = ::write(fd, file.data(), file.size());
    (void)::fsync(fd);
    ::close(fd);
    if (n != static_cast<ssize_t>(file.size()))
    {
        lg2::error("ami-smbios: short write to {PATH}", "PATH", smbiosTablePath);
        return;
    }

    try
    {
        sdbusplus::bus_t bus(ipmid_get_sd_bus_connection());
        auto method = bus.new_method_call(mdrV2Service, mdrV2ObjectPath,
                                          mdrV2Interface, "AgentSynchronizeData");
        auto reply = bus.call(method, mdrSyncTimeoutUs);
        bool synced = false;
        reply.read(synced);
    }
    catch (const sdbusplus::exception_t& e)
    {
        lg2::error("ami-smbios: AgentSynchronizeData failed: {ERR}", "ERR",
                   e.what());
    }
}

// --- host write-path enable (stock endis_share_memory) ----------------------
//
// The stock firmware toggles the platform write gate in endis_share_memory().
// The reconstructed sequence is:
//
//   open /dev/mem, mmap 0x200 at SCU 0x1e6e2000
//   SCU00 = 0x1688a8a8                      <- unlock
//   platform id = u16 at SCU + 0x66
//     if (id == 0x139 || id == 0x13b) && enable    SCU40 |= 0x1000
//   if (disable) { SCU180 &= ~0x2;  SCU40 |= 0x1000; }
//   else         { SCU180 |=  0x2;  if (id not special) SCU40 &= ~0x1000; }
//   SCU00 = 0                               <- re-lock
//
// SCU180 bit1 is SCU180_ENP2A; SCU40 bit12 is the companion bit stock only
// raises for the two special platform ids. SCU2C's region gates come up open
// from u-boot and stay untouched.
constexpr off_t scuBase = 0x1e6e2000;
constexpr size_t scuSpan = 0x200;
constexpr const char* memDev = "/dev/mem";

constexpr size_t scuOffUnlock = 0x00;
constexpr size_t scuOffCtrl40 = 0x40;
constexpr size_t scuOffPcie180 = 0x180;
constexpr size_t scuOffPlatform = 0x66;

constexpr uint32_t scuUnlockKey = 0x1688A8A8u;
constexpr uint32_t scu180EnP2A = 0x00000002u;
constexpr uint32_t scu40Shadow = 0x00001000u;

constexpr uint16_t platformIdSpecialA = 0x0139;
constexpr uint16_t platformIdSpecialB = 0x013B;

int openMemDevice()
{
    int fd = ::open(memDev, O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd >= 0)
    {
        return fd;
    }
    (void)::mknod(memDev, S_IFCHR | 0600, ::makedev(1, 1));
    return ::open(memDev, O_RDWR | O_SYNC | O_CLOEXEC);
}

bool endisShareMemory(bool enable)
{
    const int fd = openMemDevice();
    if (fd < 0)
    {
        return false;
    }
    void* map = ::mmap(nullptr, scuSpan, PROT_READ | PROT_WRITE, MAP_SHARED,
                       fd, scuBase);
    if (map == MAP_FAILED)
    {
        ::close(fd);
        return false;
    }
    volatile uint8_t* b = static_cast<volatile uint8_t*>(map);
    volatile uint32_t* r = reinterpret_cast<volatile uint32_t*>(map);

    const uint16_t platformId =
        *reinterpret_cast<volatile uint16_t*>(b + scuOffPlatform);
    const bool special = (platformId == platformIdSpecialA ||
                          platformId == platformIdSpecialB);

    r[scuOffUnlock / 4] = scuUnlockKey;
    if (enable && special)
    {
        r[scuOffCtrl40 / 4] |= scu40Shadow;
    }
    if (!enable)
    {
        r[scuOffPcie180 / 4] &= ~scu180EnP2A;
        r[scuOffCtrl40 / 4] |= scu40Shadow;
    }
    else
    {
        r[scuOffPcie180 / 4] |= scu180EnP2A;
        if (!special)
        {
            r[scuOffCtrl40 / 4] &= ~scu40Shadow;
        }
    }
    r[scuOffUnlock / 4] = 0;

    ::munmap(map, scuSpan);
    ::close(fd);
    return true;
}

void enableHostPushPath()
{
    if (!endisShareMemory(true))
    {
        lg2::error("ami-smbios: cannot map the SCU to enable the host push "
                   "path");
    }
}

bool ackWindowSlots()
{
    const int fd = openMemDevice();
    if (fd < 0)
    {
        return false;
    }
    const size_t span = shmSlotCount * shmSlotBytes;
    void* map = ::mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                       shmWindowPhys);
    if (map == MAP_FAILED)
    {
        ::close(fd);
        return false;
    }
    volatile uint8_t* base = static_cast<volatile uint8_t*>(map);
    for (size_t i = 0; i < shmSlotCount; ++i)
    {
        volatile uint32_t* slot =
            reinterpret_cast<volatile uint32_t*>(base + i * shmSlotBytes);
        slot[0] = shmSlotDone;
    }
    ::munmap(map, span);
    ::close(fd);
    return true;
}

void logDiagnostic(ipmi::Iana iana, uint8_t cmd,
                   const std::vector<uint8_t>& body, ipmi::Cc cc)
{
    static const bool enabled = std::getenv("MC12_SMBIOS_DIAG") != nullptr;
    if (!enabled || iana != ianaInventory || body.empty())
    {
        return;
    }
    const uint8_t op = body[0];
    if (op != opShmAddrQuery && op != 0x0D && op != opShmDataReq &&
        op != opGetShmAddr && op != opRedfishPost &&
        op != opSetWriteProtect && op != opSmbiosTransfer &&
        op != opSmbiosTransferAlt)
    {
        return;
    }

    // Read only a bounded prefix; log counts and anchor offsets, never data.
    constexpr size_t sampleBytes = 64 * 1024;
    size_t nonzero = 0;
    int sm = -1;
    int sm3 = -1;
    int dmi = -1;
    HostWindowMap& window = hostWindowMap();
    if (window.base == MAP_FAILED)
    {
        lg2::error("ami-smbios diag: shared window unavailable");
    }
    else
    {
        const volatile uint8_t* data = window.base;
        uint64_t rolling = 0;
        for (size_t i = 0; i < sampleBytes; ++i)
        {
            const uint8_t byte = data[i];
            nonzero += byte != 0;
            rolling = (rolling << 8) | byte;
            if (i >= 3 && sm < 0 &&
                (rolling & 0xffffffffULL) == 0x5f534d5fULL)
            {
                sm = static_cast<int>(i - 3);
            }
            if (i >= 4 && sm3 < 0 &&
                (rolling & 0xffffffffffULL) == 0x5f534d335fULL)
            {
                sm3 = static_cast<int>(i - 4);
            }
            if (i >= 4 && dmi < 0 &&
                (rolling & 0xffffffffffULL) == 0x5f444d495fULL)
            {
                dmi = static_cast<int>(i - 4);
            }
        }
        lg2::info("ami-smbios diag: cmd={CMD} op={OP} cc={CC} "
                  "nonzero={NONZERO} sm={SM} sm3={SM3} dmi={DMI}",
                  "CMD", lg2::hex, cmd, "OP", lg2::hex, op, "CC", lg2::hex,
                  cc, "NONZERO", nonzero, "SM", sm, "SM3", sm3, "DMI", dmi);
    }

    // Read-only SCU snapshot; no register is written. The node is created
    // only when the diagnostic path actually runs.
    const int fd = openMemDevice();
    if (fd < 0)
    {
        lg2::error("ami-smbios diag: SCU read unavailable");
        return;
    }
    void* map = ::mmap(nullptr, scuSpan, PROT_READ, MAP_SHARED, fd, scuBase);
    ::close(fd);
    if (map == MAP_FAILED)
    {
        lg2::error("ami-smbios diag: SCU map unavailable");
        return;
    }
    const volatile uint32_t* registers = static_cast<volatile uint32_t*>(map);
    lg2::info("ami-smbios diag: cmd={CMD} op={OP} scu2c={SCU2C} "
              "scu40={SCU40} scu180={SCU180}",
              "CMD", lg2::hex, cmd, "OP", lg2::hex, op,
              "SCU2C", lg2::hex, static_cast<uint32_t>(registers[0x2c / 4]),
              "SCU40", lg2::hex,
              static_cast<uint32_t>(registers[scuOffCtrl40 / 4]),
              "SCU180", lg2::hex,
              static_cast<uint32_t>(registers[scuOffPcie180 / 4]));
    ::munmap(map, scuSpan);
}

// --- bring-up dataset capture ----------------------------------------------
//
// MC12_DATASET_DIAG=1 dumps what the BIOS places in the shared window for the
// two dataset channels, without changing any reply:
//   0x52: the pushed dataset (LE32 length, compression byte, URL)
//   0x0C: the slot table and the lite-REST window header (slot 0x25)
// Files are bounded and stay in /tmp; this is a bring-up instrument.
void appendCaptureLog(const char* text)
{
    const int fd = ::open("/tmp/ami-dataset.log",
                          O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0)
    {
        return;
    }
    (void)::write(fd, text, std::strlen(text));
    ::close(fd);
}

void writeCaptureFile(const char* path, const uint8_t* data, size_t len)
{
    const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
    {
        return;
    }
    (void)::write(fd, data, len);
    ::close(fd);
}

std::string captureText(const uint8_t* data, size_t max)
{
    std::string out;
    for (size_t i = 0; i < max && data[i] != 0; ++i)
    {
        const char c = static_cast<char>(data[i]);
        out += (c >= 0x20 && c < 0x7f) ? c : '.';
    }
    return out;
}

void captureDataset(ipmi::Iana iana, const std::vector<uint8_t>& body)
{
    static const bool enabled = std::getenv("MC12_DATASET_DIAG") != nullptr;
    if (!enabled || iana != ianaInventory || body.empty())
    {
        return;
    }
    HostWindowMap& win = hostWindowMap();
    if (win.base == MAP_FAILED)
    {
        return;
    }
    static unsigned counter = 0;
    const uint8_t op = body[0];
    char path[64];
    char line[320];
    ++counter;
    if (op == opRedfishPost && body.size() >= 6)
    {
        const uint32_t len = rdLe32(body.data() + 1);
        const uint8_t zip = body[5];
        const std::string url = captureText(body.data() + 6, body.size() - 6);
        // The declared length is 1 in practice while a payload sits behind
        // it; keep the 32 KiB floor the earlier probe used.
        const size_t take =
            std::min<size_t>(std::max<size_t>(len, 0x8000), 1024 * 1024);
        std::snprintf(path, sizeof(path), "/tmp/ami-dataset-%u.bin", counter);
        writeCaptureFile(path, win.base, take);
        std::snprintf(line, sizeof(line),
                      "0x52 #%u len=%u zip=%u url=%s take=%zu\n", counter, len,
                      static_cast<unsigned>(zip), url.c_str(), take);
        appendCaptureLog(line);
    }
    else if (op == opShmDataReq)
    {
        // Slot 0x25 descriptor: method at +0x0c, three validated descriptor
        // bytes at +0x0d..+0x0f, URL length at +0x10, selector length at
        // +0x11, total data length (LE32) at +0x14. Data starts at 0x10000.
        const uint8_t* slot = win.base + 0x2500;
        const unsigned method = slot[0x0c];
        const unsigned d1 = slot[0x0d];
        const unsigned d2 = slot[0x0e];
        const unsigned d3 = slot[0x0f];
        const unsigned urlLen = slot[0x10];
        const unsigned selLen = slot[0x11];
        const uint32_t dataLen = rdLe32(slot + 0x14);
        const uint32_t state0 = rdLe32(slot);
        const uint32_t state8 = rdLe32(slot + 8);
        const uint8_t* data = win.base + 0x10000;
        const std::string url = captureText(data, std::min(urlLen, 255U));
        const std::string selector =
            captureText(data + urlLen, std::min(selLen, 255U));
        const size_t bodyOff = static_cast<size_t>(urlLen) + selLen;
        size_t bodyLen = dataLen > bodyOff ? dataLen - bodyOff : 0;
        bodyLen = std::min<size_t>(bodyLen, 0x8000);

        std::snprintf(path, sizeof(path), "/tmp/ami-slots-%u.bin", counter);
        writeCaptureFile(path, win.base, 0x2600);
        std::snprintf(path, sizeof(path), "/tmp/ami-window-%u.bin", counter);
        writeCaptureFile(path, data, 0x8000);
        if (bodyLen > 0)
        {
            std::snprintf(path, sizeof(path), "/tmp/ami-body-%u.bin", counter);
            writeCaptureFile(path, data + bodyOff, bodyLen);
        }
        std::snprintf(line, sizeof(line),
                      "0x0c #%u method=%u d1=%u d2=%u d3=%u urlLen=%u "
                      "selLen=%u dataLen=%u slot0=%u slot8=%u url=%s sel=%s "
                      "bodyLen=%zu\n",
                      counter, method, d1, d2, d3, urlLen, selLen, dataLen,
                      state0, state8, url.c_str(), selector.c_str(), bodyLen);
        appendCaptureLog(line);
    }
}

// --- lite-REST store (bring-up, MC12_LITE_REST) ----------------------------
//
// The BIOS uploads its setup data over the 0x0C slot channel and then reads it
// back. This keeps the uploads in memory and answers the documented routes so
// the BIOS can finish the exchange. Bring-up only; no persistence.
struct LiteStore
{
    std::string biosSettings;
    std::string biosRegistry;
    std::string bootPatch;
    std::map<std::string, std::string> bootOptions;
    std::map<std::string, std::string> staticFiles;
    bool loaded = false;
    // True while the next BIOS push should be invited (the e10bbf04c1
    // behavior). False after the full push: the current Bios object is
    // returned with no attributes, so the BIOS never applies our copy back.
    bool awaitingPush = true;
    std::string offeredRestore;
    std::string firmwareOwner;
    std::string firmwareGeneration;
    bool firmwareTransferComplete = false;
    bool receivedSettings = false;
    bool receivedRegistry = false;
    bool receivedSetupData = false;
    bool receivedBootOptions = false;
    std::string syncToken;
};

LiteStore& liteStore()
{
    static LiteStore store;
    return store;
}

// Volatile, tmpfs-backed setup store. The BIOS re-sends this data on every
// boot, so nothing here is written to persistent flash. /var/volatile is
// tmpfs on this image; it survives an ipmid restart within one BMC uptime but
// is lost on a BMC reboot, which is exactly the desired lifetime.
constexpr const char* liteStoreRoot = "/var/volatile/mc12-le0/bios";

std::string liteStorePath(const std::string& name)
{
    return std::string(liteStoreRoot) + "/" + name;
}

void ensureLiteStoreDir()
{
    ::mkdir("/var/volatile/mc12-le0", 0700);
    ::mkdir(liteStoreRoot, 0700);
    ::mkdir(liteStorePath("static").c_str(), 0700);
    ::mkdir(liteStorePath("boot-options").c_str(), 0700);
}

std::string readLiteText(const std::string& path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        return {};
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > 16U * 1024U * 1024U)
    {
        ::close(fd);
        return {};
    }
    std::string data(static_cast<size_t>(st.st_size), '\0');
    size_t done = 0;
    while (done < data.size())
    {
        const ssize_t n = ::read(fd, data.data() + done, data.size() - done);
        if (n <= 0)
        {
            ::close(fd);
            return {};
        }
        done += static_cast<size_t>(n);
    }
    ::close(fd);
    return data;
}

void writeLiteText(const std::string& path, const std::string& data)
{
    writeCaptureFile(path.c_str(), reinterpret_cast<const uint8_t*>(data.data()),
                     data.size());
}

bool liteFileExists(const std::string& path)
{
    return ::access(path.c_str(), F_OK) == 0;
}

std::string liteSafeName(const std::string& name)
{
    std::string out;
    out.reserve(name.size());
    for (const unsigned char c : name)
    {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                        c == '-';
        out += ok ? static_cast<char>(c) : '_';
    }
    if (out.empty() || out == "." || out == "..")
    {
        return "_";
    }
    return out;
}

void loadLiteMap(const std::string& dir,
                 std::map<std::string, std::string>& out)
{
    DIR* d = ::opendir(dir.c_str());
    if (d == nullptr)
    {
        return;
    }
    while (struct dirent* ent = ::readdir(d))
    {
        if (ent->d_name[0] == '.')
        {
            continue;
        }
        const std::string name = ent->d_name;
        const std::string path = dir + "/" + name;
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        {
            continue;
        }
        out[name] = readLiteText(path);
    }
    ::closedir(d);
}

void loadLiteStore()
{
    LiteStore& store = liteStore();
    if (store.loaded)
    {
        return;
    }
    store.loaded = true;
    ensureLiteStoreDir();
    store.biosSettings = readLiteText(liteStorePath("settings.json"));
    store.biosRegistry = readLiteText(liteStorePath("registry.json"));
    store.bootPatch = readLiteText(liteStorePath("boot.patch"));
    store.syncToken = readLiteText(liteStorePath("sync.token"));
    store.awaitingPush = readLiteText(liteStorePath("state")) != "synced";
    loadLiteMap(liteStorePath("static"), store.staticFiles);
    loadLiteMap(liteStorePath("boot-options"), store.bootOptions);
}

std::string computeLiteToken()
{
    const LiteStore& store = liteStore();
    // Stable, non-secret sync marker for operators. Not sent back as BIOS
    // attributes; it just identifies the captured settings version.
    uint64_t hash = 14695981039346656037ULL;
    for (const std::string* text : {&store.biosSettings, &store.biosRegistry})
    {
        for (const unsigned char c : *text)
        {
            hash ^= c;
            hash *= 1099511628211ULL;
        }
    }
    char token[32];
    std::snprintf(token, sizeof(token), "%016llx",
                  static_cast<unsigned long long>(hash));
    return token;
}

void persistLiteStore()
{
    LiteStore& store = liteStore();
    ensureLiteStoreDir();
    if (store.syncToken.empty())
    {
        store.syncToken = computeLiteToken();
    }
    writeLiteText(liteStorePath("settings.json"), store.biosSettings);
    writeLiteText(liteStorePath("registry.json"), store.biosRegistry);
    writeLiteText(liteStorePath("boot.patch"), store.bootPatch);
    writeLiteText(liteStorePath("sync.token"), store.syncToken);
    writeLiteText(liteStorePath("state"),
                  store.awaitingPush ? "awaiting-push" : "synced");
    for (const auto& [name, data] : store.staticFiles)
    {
        writeLiteText(liteStorePath("static/" + liteSafeName(name)), data);
    }
    for (const auto& [id, data] : store.bootOptions)
    {
        writeLiteText(liteStorePath("boot-options/" + liteSafeName(id)), data);
    }
}

// Firmware completion is a lifecycle signal, independent of full capture.
// Only mode 4 or the authenticated stock Snapshot endpoint acknowledges it.
void observeFirmwareTransfer()
{
    LiteStore& store = liteStore();
    const auto state = mc12::hostif::readState();
    if (!state || !state->enabled || state->transferGeneration.empty())
    {
        store.firmwareOwner.clear();
        store.firmwareGeneration.clear();
        store.firmwareTransferComplete = false;
        return;
    }
    const bool fresh = store.firmwareOwner != state->owner ||
                       store.firmwareGeneration != state->transferGeneration;
    if (fresh)
    {
        store.firmwareOwner = state->owner;
        store.firmwareGeneration = state->transferGeneration;
        store.awaitingPush = true;
        store.receivedSettings = false;
        store.receivedRegistry = false;
        store.receivedSetupData = false;
        store.receivedBootOptions = false;
    }
    if (fresh || store.firmwareTransferComplete != state->biosInventoryTransferComplete)
    {
        store.firmwareTransferComplete = state->biosInventoryTransferComplete;
        writeLiteText(liteStorePath("firmware-transfer.json"),
            nlohmann::json{{"owner", store.firmwareOwner},
                           {"generation", store.firmwareGeneration},
                           {"BIOSInventoryTransferComplete", store.firmwareTransferComplete}}.dump());
    }
}

bool liteSyncEnabled()
{
    static const bool enabled = std::getenv("MC12_LITE_REST_SYNC") != nullptr ||
                                std::getenv("MC12_LITE_REST_CAPTURE") != nullptr;
    return enabled;
}

bool liteRestorePending()
{
    return liteFileExists(liteStorePath("restore.json"));
}

// Read an operator-supplied restore map. Accept either a bare Attributes map
// or a complete Bios object containing one. The map is only used in the
// pending SD object for a deliberate restore; it is never echoed into the
// current Bios object on ordinary sync boots.
std::string liteRestoreAttributes()
{
    const auto json = nlohmann::json::parse(
        readLiteText(liteStorePath("restore.json")), nullptr, false);
    if (!json.is_object())
    {
        return {};
    }
    const auto& attrs = json.contains("Attributes") ? json["Attributes"] : json;
    if (!attrs.is_object() || attrs.empty())
    {
        return {};
    }
    for (const auto& [key, value] : attrs.items())
    {
        if (key.empty() || !(value.is_string() || value.is_boolean() ||
                             value.is_number()))
        {
            return {};
        }
    }
    return attrs.dump();
}

std::string liteCurrentBiosResponse(const std::string& url)
{
    const LiteStore& store = liteStore();
    const std::string token = store.syncToken.empty() ? std::string("Dummyetag") : store.syncToken;
    return std::string(R"({"@odata.type":"#Bios.1.0.6.Bios","@odata.id":")") +
           url +
           R"(","Id":"Bios","Name":"BIOS Configuration Current Settings","Description":"BIOS Configuration Current Settings","AttributeRegistry":"BiosAttributeRegistry","@Redfish.Settings":{"@odata.type":"#Settings.v1_2_1.Settings","ETag":")" +
           token +
           R"(","Messages":[]},"Attributes":{}})";
}

std::string litePendingBiosResponse(const std::string& url,
                                    const std::string& id,
                                    const std::string& name)
{
    LiteStore& store = liteStore();
    const std::string token = store.syncToken.empty() ? std::string("Dummyetag") : store.syncToken;
    std::string attrs = id == "SD" && liteRestorePending()
                            ? liteRestoreAttributes() : "{}";
    // F21 treats any non-empty pending object as an apply request, even
    // with empty Attributes. Only an explicit restore may return a body.
    if (attrs.empty() || attrs == "{}" || attrs.front() != '{' ||
        attrs.back() != '}')
    {
        if (id == "SD")
        {
            store.offeredRestore.clear();
        }
        return {};
    }
    if (id == "SD")
    {
        store.offeredRestore = attrs;
    }
    return std::string(R"({"@odata.type":"#Bios.1.0.6.Bios","@odata.id":")") +
           url + R"(","Id":")" + id + R"(","Name":")" + name +
           R"(","Description":")" + name +
           R"(","AttributeRegistry":"BiosAttributeRegistry","@Redfish.Settings":{"@odata.type":"#Settings.v1_2_1.Settings","ETag":")" +
           token + R"(","Messages":[]},"Attributes":)" + attrs + "}";
}

bool liteRestoreApplied(const std::string& decoded)
{
    const LiteStore& store = liteStore();
    if (store.offeredRestore.empty() ||
        store.offeredRestore != liteRestoreAttributes())
    {
        return false;
    }
    const auto current = nlohmann::json::parse(decoded, nullptr, false);
    if (!current.is_object() || !current.contains("Attributes") ||
        !current["Attributes"].is_object())
    {
        return false;
    }
    const auto desired = nlohmann::json::parse(store.offeredRestore);
    for (const auto& [key, value] : desired.items())
    {
        if (!current["Attributes"].contains(key) ||
            current["Attributes"][key] != value)
        {
            return false;
        }
    }
    return true;
}

bool liteFullPushComplete()
{
    const LiteStore& store = liteStore();
    return store.receivedSettings && store.receivedRegistry &&
           store.receivedSetupData && store.receivedBootOptions;
}

bool lzmaAloneDecompress(const uint8_t* data, size_t len, std::string& out)
{
    if (len < 2 || data[0] != 0x5d)
    {
        return false;
    }
    lzma_stream strm = LZMA_STREAM_INIT;
    if (lzma_alone_decoder(&strm, UINT64_MAX) != LZMA_OK)
    {
        return false;
    }
    out.clear();
    uint8_t buffer[16384];
    strm.next_in = data;
    strm.avail_in = len;
    lzma_ret ret = LZMA_OK;
    while (ret == LZMA_OK)
    {
        strm.next_out = buffer;
        strm.avail_out = sizeof(buffer);
        ret = lzma_code(&strm, LZMA_FINISH);
        out.append(reinterpret_cast<const char*>(buffer),
                   sizeof(buffer) - strm.avail_out);
        if (out.size() > 4U * 1024U * 1024U)
        {
            ret = LZMA_MEM_ERROR;
        }
    }
    lzma_end(&strm);
    return ret == LZMA_STREAM_END;
}

std::string jsonStringField(const std::string& json, const std::string& key)
{
    const std::string pattern = "\"" + key + "\":";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos)
    {
        return {};
    }
    pos += pattern.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t'))
    {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != '"')
    {
        return {};
    }
    const size_t end = json.find('"', pos + 1);
    if (end == std::string::npos)
    {
        return {};
    }
    return json.substr(pos + 1, end - pos - 1);
}

bool endsWith(const std::string& value, const std::string& suffix)
{
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(),
                         suffix) == 0;
}

void storeMultipartFiles(const std::string& body)
{
    const size_t lineEnd = body.find("\r\n");
    if (lineEnd == std::string::npos || body.rfind("--", 0) != 0)
    {
        return;
    }
    const std::string boundary = body.substr(0, lineEnd);
    size_t pos = 0;
    while (true)
    {
        const size_t start = body.find(boundary, pos);
        if (start == std::string::npos)
        {
            break;
        }
        pos = start + boundary.size();
        if (body.compare(pos, 2, "--") == 0)
        {
            break;
        }
        const size_t headerEnd = body.find("\r\n\r\n", pos);
        if (headerEnd == std::string::npos)
        {
            break;
        }
        const size_t next = body.find(boundary, headerEnd + 4);
        if (next == std::string::npos)
        {
            break;
        }
        const std::string headers = body.substr(pos, headerEnd - pos);
        std::string payload = body.substr(headerEnd + 4, next - headerEnd - 4);
        if (payload.size() >= 2 &&
            payload.compare(payload.size() - 2, 2, "\r\n") == 0)
        {
            payload.resize(payload.size() - 2);
        }
        const size_t namePos = headers.find("filename=\"");
        if (namePos != std::string::npos)
        {
            const size_t quote = headers.find('"', namePos + 10);
            if (quote != std::string::npos)
            {
                liteStore().staticFiles[headers.substr(
                    namePos + 10, quote - namePos - 10)] = std::move(payload);
            }
        }
        pos = next;
    }
}

void writeLe32(uint8_t* p, uint32_t value)
{
    p[0] = static_cast<uint8_t>(value);
    p[1] = static_cast<uint8_t>(value >> 8);
    p[2] = static_cast<uint8_t>(value >> 16);
    p[3] = static_cast<uint8_t>(value >> 24);
}

std::string bootOptionsCollection()
{
    std::string body =
        R"({"@odata.id":"/redfish/v1/Systems/Self/BootOptions",)"
        R"("Name":"Boot Options","Members@odata.count":)";
    body += std::to_string(liteStore().bootOptions.size());
    body += R"(,"Members":[)";
    bool first = true;
    for (const auto& entry : liteStore().bootOptions)
    {
        if (!first)
        {
            body += ',';
        }
        first = false;
        body += R"({"@odata.id":"/redfish/v1/Systems/Self/BootOptions/)";
        body += entry.first;
        body += R"("})";
    }
    body += "]}";
    return body;
}

// Answers one BIOS lite-REST request and stores what it uploads. The BIOS
// polls slot+0 for 6 and reads the response length at slot+0x14; GET bodies
// are read from 0x10000, non-GET bodies are discarded.
void serveLiteRest()
{
    static const bool enabled = std::getenv("MC12_LITE_REST") != nullptr;
    if (!enabled)
    {
        return;
    }
    const int fd = openMemDevice();
    if (fd < 0)
    {
        return;
    }
    // The registry response is ~284 KiB, so map enough for it plus the data
    // window offset; a smaller map would be overflowed by the memcpy below.
    constexpr size_t mapBytes = 0x80000;
    void* map = ::mmap(nullptr, mapBytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                       fd, shmWindowPhys);
    ::close(fd);
    if (map == MAP_FAILED)
    {
        lg2::error("ami-smbios: lite-REST window map failed");
        return;
    }
    loadLiteStore();
    observeFirmwareTransfer();
    const bool sync = liteSyncEnabled();
    uint8_t* base = static_cast<uint8_t*>(map);
    uint8_t* slot = base + 0x2500;
    const unsigned method = slot[0x0c];
    const unsigned urlLen = slot[0x10];
    const unsigned selLen = slot[0x11];
    if (urlLen == 0 || urlLen > 255 || selLen > 255)
    {
        ::munmap(map, mapBytes);
        return;
    }
    const std::string url(reinterpret_cast<const char*>(base + 0x10000),
                          urlLen);
    const uint32_t dataLen = rdLe32(slot + 0x14);
    const size_t bodyOff = urlLen + selLen;
    size_t bodyLen = 0;
    std::string received;
    // GET responses are produced locally; do not interpret the stale response
    // length in the slot as a request body. For uploads, cap the read to the
    // mapped window (the old code could over-read a stale large length).
    if (method != 0 && dataLen > bodyOff && bodyOff < mapBytes - 0x10000)
    {
        const size_t available = mapBytes - 0x10000 - bodyOff;
        bodyLen = std::min<size_t>(dataLen - bodyOff,
                                   std::min<size_t>(available, 1024U * 1024U));
        if (bodyLen > 0)
        {
            received.assign(
                reinterpret_cast<const char*>(base + 0x10000 + bodyOff),
                bodyLen);
        }
    }

    std::string decoded;
    if (!received.empty() &&
        !lzmaAloneDecompress(
            reinterpret_cast<const uint8_t*>(received.data()), received.size(),
            decoded))
    {
        decoded = received;
    }

    LiteStore& store = liteStore();
    std::string body;
    if (method == 0)
    {
        if (url == "/redfish/v1/")
        {
            if (sync && !liteRestorePending() &&
                store.firmwareGeneration.empty())
            {
                // Each driver cycle starts with the service root. Invite a
                // fresh push for this cycle; after the full push the current
                // Bios object goes back to an empty attribute map.
                store.awaitingPush = true;
                store.receivedSettings = false;
                store.receivedRegistry = false;
                store.receivedSetupData = false;
                store.receivedBootOptions = false;
            }
            body = R"({"@odata.id":"/redfish/v1/","Id":"RootService",)"
                   R"("Name":"Root Service","RedfishVersion":"1.7.0",)"
                   R"("UUID":"00000000-0000-0000-0000-000000000000",)"
                   R"("Systems":{"@odata.id":"/redfish/v1/Systems"},)"
                   R"("Chassis":{"@odata.id":"/redfish/v1/Chassis"},)"
                   R"("Links":{"Sessions":{"@odata.id":)"
                   R"("/redfish/v1/SessionService/Sessions"}}})";
        }
        else if (url == "/redfish/v1/Systems/Self")
        {
            body = R"({"@odata.id":"/redfish/v1/Systems/Self","Id":"Self",)"
                   R"("Name":"System","BiosVersion":"F21",)"
                   R"("Boot":{"BootSourceOverrideEnabled":"Disabled",)"
                   R"("BootSourceOverrideTarget":"None"},)"
                   R"("Links":{"Chassis":[{"@odata.id":)"
                   R"("/redfish/v1/Chassis/Self"}]}})";
        }
        else if (url == "/redfish/v1/Systems/Self/Bios" ||
                 url == "/redfish/v1/Systems/1/Bios")
        {
            if (sync && store.awaitingPush && !store.firmwareTransferComplete &&
                !liteRestorePending())
            {
                // The old root responder shape: no Attributes member. This
                // invites the BIOS to upload its current setup payload.
                body = R"({"@odata.id":")" + url + R"("})";
            }
            else if (sync)
            {
                // Sync-safe: no stored attributes are served back. The BIOS
                // sees no desired settings and therefore does not apply our
                // copy or enter the reset loop.
                body = liteCurrentBiosResponse(url);
            }
            else
            {
                body = R"({"@odata.id":"/redfish/v1/Systems/Self/Bios",)"
                       R"("Id":"Bios","Name":"BIOS Configuration Current "
                       R"(Settings","AttributeRegistry":"BiosAttributeRegistry",)"
                       R"("Attributes":{}})";
            }
        }
        else if (url == "/redfish/v1/Registries")
        {
            body = R"({"@odata.id":"/redfish/v1/Registries",)"
                   R"("Name":"Registry Repository",)"
                   R"("Members@odata.count":1,"Members":[{"@odata.id":)"
                   R"("/redfish/v1/Registries/BiosAttributeRegistry.json"}]})";
        }
        else if (url == "/redfish/v1/Registries/BiosAttributeRegistry.json")
        {
            body = store.biosRegistry.empty()
                       ? R"({"@odata.id":"/redfish/v1/Registries/)"
                         R"(BiosAttributeRegistry.json"})"
                       : store.biosRegistry;
        }
        else if (url == "/redfish/v1/Systems/Self/BootOptions")
        {
            body = bootOptionsCollection();
        }
        else if (url == "/redfish/v1/Systems/Self/Bios/SD" ||
                 url == "/redfish/v1/Systems/1/Bios/SD")
        {
            body = sync ? litePendingBiosResponse(
                              url, "SD", "BIOS Configuration Pending Settings")
                        : std::string{};
        }
        else if (url == "/redfish/v1/bios/defaultSD")
        {
            body = sync ? litePendingBiosResponse(
                              url, "defaultSD",
                              "BIOS Configuration Default Pending Settings")
                        : std::string{};
        }
        else if (url == "/redfish/v1/Systems/Self/Bios/Actions/"
                         "Bios.ChangePassword" ||
                 url == "/redfish/v1/Systems/Self/Bios/Actions/"
                         "Bios.ResetBios")
        {
            // Keep the password/reset action bodies empty; a stub object is
            // imported by this BIOS as a password and causes retries.
            body.clear();
        }
        else if (url.rfind("/redfish/v1/Systems/Self/BootOptions/", 0) == 0)
        {
            const std::string id = url.substr(
                std::string("/redfish/v1/Systems/Self/BootOptions/").size());
            const auto it = store.bootOptions.find(id);
            body = it != store.bootOptions.end()
                       ? it->second
                       : R"({"@odata.id":")" + url + R"("})";
        }
        else
        {
            body = R"({"@odata.id":")" + url + R"("})";
        }
        constexpr size_t dataOff = 0x10000;
        if (body.size() > mapBytes - dataOff)
        {
            lg2::error("ami-smbios: lite-REST response too large: {LEN}",
                       "LEN", body.size());
            body.resize(mapBytes - dataOff);
        }
        std::memcpy(base + dataOff, body.data(), body.size());
        slot[0x10] = 0;
        slot[0x11] = 0;
        writeLe32(slot + 0x14, static_cast<uint32_t>(body.size()));
    }
    else if (method == 1)
    {
        if (endsWith(url, "/Systems/Self/Bios") ||
            endsWith(url, "/Systems/1/Bios"))
        {
            if (!decoded.empty() && decoded[0] == '{')
            {
                store.biosSettings = decoded;
                store.receivedSettings = true;
            }
        }
        else if (endsWith(url, "/Registries/BiosAttributeRegistry.json"))
        {
            if (!decoded.empty() && decoded[0] == '{')
            {
                store.biosRegistry = decoded;
                store.receivedRegistry = true;
            }
        }
        else if (url == "/redfish/v1/BiosStaticFiles")
        {
            store.staticFiles.erase("SetupData.xml");
            storeMultipartFiles(decoded);
            store.receivedSetupData =
                store.staticFiles.contains("SetupData.xml");
        }
        else if (endsWith(url, "/Systems/Self/BootOptions"))
        {
            const std::string id = jsonStringField(decoded, "Id");
            if (!id.empty())
            {
                store.bootOptions[id] = decoded;
                store.receivedBootOptions = true;
            }
        }
        if (liteRestorePending() && liteRestoreApplied(decoded) &&
            (endsWith(url, "/Systems/Self/Bios") ||
             endsWith(url, "/Systems/1/Bios")))
        {
            // The BIOS applied the operator-requested restore and pushed its
            // new current settings. Clear the pending restore instead of
            // offering it again on the next boot.
            if (::unlink(liteStorePath("restore.json").c_str()) == 0)
            {
                store.offeredRestore.clear();
            }
            store.awaitingPush = false;
            store.syncToken = computeLiteToken();
        }
        else if (sync && liteFullPushComplete())
        {
            // A complete cycle has been captured. Subsequent GETs return an
            // empty current attribute map, not our stored copy.
            store.awaitingPush = false;
            store.syncToken = computeLiteToken();
        }
        persistLiteStore();
        writeLe32(slot + 0x14, 0);
    }
    else if (method == 2)
    {
        store.bootPatch = decoded;
        persistLiteStore();
        writeLe32(slot + 0x14, 0);
    }
    else if (method == 7)
    {
        const std::string prefix = "/redfish/v1/Systems/Self/BootOptions/";
        if (url.rfind(prefix, 0) == 0)
        {
            store.bootOptions.erase(url.substr(prefix.size()));
            persistLiteStore();
        }
        writeLe32(slot + 0x14, 0);
    }
    else
    {
        writeLe32(slot + 0x14, 0);
    }

    char line[384];
    std::snprintf(line, sizeof(line),
                  "lite-rest method=%u url=%s selLen=%u bodyLen=%zu "
                  "respLen=%zu settings=%zu registry=%zu options=%zu "
                  "files=%zu\n",
                  method, url.c_str(), selLen, bodyLen, body.size(),
                  store.biosSettings.size(), store.biosRegistry.size(),
                  store.bootOptions.size(), store.staticFiles.size());
    appendCaptureLog(line);
    ::munmap(map, mapBytes);
}

ipmi::RspType<std::vector<uint8_t>> handleAmiOemCommand(
    ipmi::message::Request::ptr request, const std::vector<uint8_t>& body)
{
    const ipmi::Context::ptr ctx = request->ctx;
    const uint8_t cmd = ctx->cmd;

    // The framework already consumed the 3-byte IANA before dispatching, but
    // Payload::data()/size() report the whole buffer.
    const uint8_t* raw = request->payload.data();
    const size_t rawLen = request->payload.size();
    ipmi::Iana iana = 0;
    if (rawLen >= ianaBytes)
    {
        iana = static_cast<ipmi::Iana>(raw[0] | (raw[1] << 8) |
                                       (raw[2] << 16));
    }

    captureDataset(iana, body);

    // The push is complete by the time it is announced, so publish from here.
    if (!body.empty() && iana == ianaInventory && body.size() >= 3 &&
        (body[0] == opSmbiosTransfer || body[0] == opSmbiosTransferAlt))
    {
        const size_t windowLen = static_cast<size_t>(body[1]) |
                                 (static_cast<size_t>(body[2]) << 8);
        if (windowLen > 0)
        {
            HostWindowMap& win = hostWindowMap();
            if (win.base != MAP_FAILED)
            {
                publishSmbiosToInventory(win.base, windowLen);
            }
            else
            {
                lg2::error("ami-smbios: host-push window is not mapped");
            }
        }
    }

    std::vector<uint8_t> reply;
    if (body.size() <= maxEchoBytes)
    {
        reply = body;
    }

    switch (cmd)
    {
        case cmdAmiAllocateMemory:
            // Carry only the leading id, not the buffer name.
            reply.assign(body.begin(),
                         body.begin() + std::min<size_t>(4, body.size()));
            break;
        case cmdAmiFreeMemory:
        case cmdAmiCopyMemory:
        case 0x11:
        case cmdAmiAddExtendSelEntries:
            reply.clear();
            break;
        case cmdAmiReadMemory:
            if (body.size() >= 12)
            {
                constexpr uint32_t maxReadBack = 240;
                const uint32_t len = static_cast<uint32_t>(body[8]) |
                                     (static_cast<uint32_t>(body[9]) << 8) |
                                     (static_cast<uint32_t>(body[10]) << 16) |
                                     (static_cast<uint32_t>(body[11]) << 24);
                if (len > 0 && len <= maxReadBack)
                {
                    reply.assign(len, 0x00);
                }
            }
            break;
        case cmdAmiCompareMemory:
            reply.assign(1, compareNotEqual);
            break;
        default:
            break;
    }

    // Stock-shaped replies for the window-anchored ops.
    if (!body.empty() && iana == ianaInventory)
    {
        const uint8_t op = body[0];
        std::vector<uint8_t> stock;
        if (op == opShmAddrQuery)
        {
            lg2::info("ami-smbios: GetShmAddr reply CC=0x00 cmd={CMD} "
                      "op={OP}",
                      "CMD", lg2::hex, cmd, "OP", lg2::hex, op);

            // _GetShmAddr_ re-asserts the write path before answering.
            if (!endisShareMemory(true))
            {
                lg2::error("ami-smbios: cannot re-enable the host write path");
            }
            stock = {static_cast<uint8_t>(shmWindowPhys),
                     static_cast<uint8_t>(shmWindowPhys >> 8),
                     static_cast<uint8_t>(shmWindowPhys >> 16),
                     static_cast<uint8_t>(shmWindowPhys >> 24), 0x01};
        }
        else if (op == opGetShmAddr)
        {
            // Stock _SetShmBiosSetupReady_ (cmd 0x20) and
            // _GetShmBiosSetupReady_ (cmd 0x21) answer with no data and have
            // no side effects. The window address belongs to op 0x0A only.
            reply.clear();
        }
        else if (op == opSetWriteProtect && body.size() >= 2)
        {
            // body[1] 0 opens the window, 1 closes it; stock succeeds with
            // no reply data.
            const bool enable = (body[1] == 0x00);
            if (!endisShareMemory(enable))
            {
                lg2::error("ami-smbios: cannot toggle the host write path");
            }
            reply.clear();
        }
        else if (op == opShmDataReq)
        {
            // Stock _SetShmDataReq_ acknowledges every slot in the shared
            // window with the done marker and succeeds with no reply data.
            // Without it the BIOS retries the whole exchange about every
            // 40 seconds.
            serveLiteRest();
            if (ackWindowSlots())
            {
                lg2::info("ami-smbios: window slots acknowledged");
            }
            else
            {
                lg2::error("ami-smbios: cannot acknowledge window slots");
            }
            reply.clear();
        }
        else if (op == opBmcEvent && cmd == cmdAmiAllocateMemory)
        {
            // Stock _SetBmcEvent_ accepts one data byte and succeeds with no
            // data; 0x0E is a no-op event on this BIOS.
            reply.clear();
        }
        else if (op == opBmcEvent && body.size() == 1)
        {
            // Stock _GetBmcEvent_ answers a four-byte LE event bitmap after
            // the IANA and the BIOS tests bit 7 of the first byte. The crash
            // dump is off on this board, so stock's bitmap reads zero.
            reply = {0x00, 0x00, 0x00, 0x00};
        }
        else if ((op == opSmbiosTransfer || op == opSmbiosTransferAlt) &&
                 body.size() >= 5)
        {
            stock = {body[3], body[4], 0x00, 0x00, 0x00};
        }
        else if (op == opRedfishPost && body.size() >= 6)
        {
            // The Redfish dataset is not consumed yet; keep the stock reply
            // shape so the BIOS does not stall on it.
            stock = {body[1], body[2], body[3], body[4], body[5],
                     0x00,     0x00,     0x00,     0x01};
        }
        if (!stock.empty())
        {
            reply = std::move(stock);
        }
    }

    logDiagnostic(iana, cmd, body, ipmi::ccSuccess);
    return ipmi::responseSuccess(reply);
}

void registerAmiSmbios() __attribute__((constructor));

void registerAmiSmbios()
{
    enableHostPushPath();

    for (const ipmi::Iana iana : {ianaInventory, ianaSecondary})
    {
        // The host KCS channel is session-less, which ipmid runs at Admin
        // privilege. Requiring Admin keeps network User/Operator sessions out
        // of the SCU write path.
        ipmi::registerOemHandler(
            ipmi::prioOemBase, iana, ipmi::cmdWildcard,
            ipmi::Privilege::Admin,
            [](ipmi::message::Request::ptr request,
               const std::vector<uint8_t>& body) {
                return handleAmiOemCommand(request, body);
            });
    }

    lg2::info("ami-smbios: registered NetFn 0x2E handlers for IANA "
              "{IANA1}/{IANA2}",
              "IANA1", lg2::hex, ianaInventory, "IANA2", lg2::hex,
              ianaSecondary);
}

} // namespace
