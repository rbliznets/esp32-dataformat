#include "CNvsSystem.h"
#include "CLittlefsSystem.h"
#include "CStorageTrial.h"
#include "storage_stubs.h"
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>

constexpr size_t page = 4096;
std::array<uint8_t, 4 * page> mainBytes, backupBytes;
esp_partition_t mainPart{mainBytes.size()}, backupPart{backupBytes.size()};
esp_partition_t fsPart{1024 * 1024, false, false, ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_LITTLEFS};
esp_partition_t otaData{8192, false, false, ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA};
bool backupMissing = false;
int nvsCalls = 0, nvsErase = 0, opens = 0;
esp_err_t mainInit = ESP_OK, backupInit = ESP_OK;
int registers = 0, unregisters = 0, formats = 0, recoveries = 0;
bool readonly = false, mounted = false, expectFormat = true;
esp_err_t mountStatus = ESP_OK, unmountStatus = ESP_OK, infoStatus = ESP_OK;
size_t usedSize = 1024, faultOffset = mainBytes.size();
int actualWrites = 0;
bool nvsRepairsDuringInit = false, fsRepairsDuringMount = false;

extern "C" esp_err_t __wrap_esp_partition_write(const esp_partition_t *, size_t, const void *, size_t);
extern "C" esp_err_t __wrap_esp_partition_write_raw(const esp_partition_t *, size_t, const void *, size_t);
extern "C" esp_err_t __wrap_esp_partition_erase_range(const esp_partition_t *, size_t, size_t);
extern "C" esp_err_t __real_esp_partition_write(const esp_partition_t *, size_t, const void *, size_t)
{
    ++actualWrites;
    return ESP_OK;
}
extern "C" esp_err_t __real_esp_partition_write_raw(const esp_partition_t *, size_t, const void *, size_t)
{
    ++actualWrites;
    return ESP_OK;
}
extern "C" esp_err_t __real_esp_partition_erase_range(const esp_partition_t *, size_t, size_t)
{
    ++actualWrites;
    return ESP_OK;
}

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    assert(type == ESP_PARTITION_TYPE_DATA);
    if (subtype == ESP_PARTITION_SUBTYPE_DATA_LITTLEFS) return &fsPart;
    assert(subtype == ESP_PARTITION_SUBTYPE_DATA_NVS);
    if (std::strcmp(label, "nvs") == 0) return &mainPart;
    assert(std::strcmp(label, "nvs2") == 0);
    return backupMissing ? nullptr : &backupPart;
}
esp_err_t esp_partition_read_raw(const esp_partition_t *p, size_t offset, void *dst, size_t len)
{
    if (p == &mainPart && offset == faultOffset) return ESP_FAIL;
    auto &src = p == &mainPart ? mainBytes : backupBytes;
    assert(offset + len <= src.size());
    std::memcpy(dst, src.data() + offset, len);
    return ESP_OK;
}
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, uint32_t len)
{
    crc = ~crc;
    while (len-- != 0)
    {
        crc ^= *data++;
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return ~crc;
}
void writeHeader(std::array<uint8_t, 4 * page> &bytes, size_t pageNo, uint32_t state, uint8_t version = 0xfe)
{
    uint8_t *hdr = bytes.data() + pageNo * page;
    const uint32_t seq = static_cast<uint32_t>(pageNo);
    std::memcpy(hdr, &state, sizeof(state));
    std::memcpy(hdr + 4, &seq, sizeof(seq));
    hdr[8] = version;
    const uint32_t crc = esp_rom_crc32_le(0xffffffff, hdr + 4, 24);
    std::memcpy(hdr + 28, &crc, sizeof(crc));
}
esp_err_t nvs_flash_init()
{
    ++nvsCalls;
    if (nvsRepairsDuringInit)
    {
        const uint8_t repair = 0xfe;
        // IDF may ignore individual repair errors and return a successful init.
        assert(__wrap_esp_partition_write(&mainPart, 0, &repair, 1) == ESP_ERR_NOT_ALLOWED);
        return ESP_OK;
    }
    return mainInit;
}
esp_err_t nvs_flash_init_partition(const char *) { ++nvsCalls; return backupInit; }
esp_err_t nvs_flash_deinit() { return ESP_OK; }
esp_err_t nvs_flash_deinit_partition(const char *) { return ESP_OK; }
esp_err_t nvs_flash_erase() { ++nvsErase; mainInit = ESP_OK; return ESP_OK; }
esp_err_t nvs_flash_erase_partition(const char *) { ++nvsErase; backupInit = ESP_OK; return ESP_OK; }
esp_err_t nvs_open(const char *, int, nvs_handle_t *handle) { ++opens; *handle = 1; return ESP_OK; }
esp_err_t nvs_open_from_partition(const char *part, const char *ns, nvs_open_mode_t, nvs_handle_t *handle)
{
    assert(part != nullptr && ns != nullptr && std::strcmp(part, ns) == 0);
    ++opens;
    *handle = 1;
    return ESP_OK;
}
esp_err_t esp_vfs_littlefs_register(const esp_vfs_littlefs_conf_t *cfg)
{
    assert(!mounted);
    assert(std::strcmp(cfg->base_path, "/spiffs") == 0);
    assert(!cfg->dont_mount && !cfg->grow_on_mount);
    assert(cfg->format_if_mount_failed == (expectFormat && !cfg->read_only));
    if (cfg->read_only) assert(cfg->partition != &fsPart && cfg->partition->readonly && !fsPart.readonly);
    else assert(!cfg->partition);
    readonly = cfg->read_only;
    ++registers;
    if (fsRepairsDuringMount)
        assert(__wrap_esp_partition_erase_range(&fsPart, 0, page) == ESP_ERR_NOT_ALLOWED);
    mounted = mountStatus == ESP_OK;
    return mountStatus;
}
esp_err_t esp_vfs_littlefs_unregister(const char *)
{
    assert(mounted);
    ++unregisters;
    if (unmountStatus == ESP_OK) mounted = false;
    return unmountStatus;
}
esp_err_t esp_littlefs_info(const char *, size_t *total, size_t *used)
{
    assert(mounted);
    *total = fsPart.size;
    *used = usedSize;
    return infoStatus;
}
esp_err_t esp_littlefs_format(const char *) { assert(!readonly); ++formats; return ESP_OK; }
DIR trialRoot;
bool hasStagedFile = false, hasReadError = false;
int trialReads = 0;
DIR *opendir(const char *)
{
    assert(mounted && !readonly);
    if (CStorageTrial::clean())
    {
        trialReads = 0;
        return &trialRoot;
    }
    ++recoveries;
    return nullptr;
}
dirent *readdir(DIR *dir)
{
    assert(dir == &trialRoot);
    if (hasReadError)
        errno = EIO;
    static dirent staged{"config.json$", DT_REG};
    return hasStagedFile && trialReads++ == 0 ? &staged : nullptr;
}

int main()
{
    mainBytes.fill(0xff);
    backupBytes.fill(0xff);
    constexpr uint32_t active = 0xfffffffe, full = 0xfffffffc;
    assert(CNvsSystem::probe()); // factory/empty NVS accepted
    writeHeader(mainBytes, 0, active);
    writeHeader(backupBytes, 0, full, 0xff); // IDF accepts old on-flash version
    assert(CNvsSystem::probe());
    writeHeader(backupBytes, 0, full, 0xfd);
    assert(!CNvsSystem::probe());
    writeHeader(backupBytes, 0, full);
    backupBytes[28] ^= 1;
    assert(!CNvsSystem::probe());
    writeHeader(backupBytes, 0, full);
    mainBytes[3 * page + 512] = 0;
    assert(!CNvsSystem::probe());
    mainBytes[3 * page + 512] = 0xff;
    faultOffset = 256;
    assert(!CNvsSystem::probe());
    faultOffset = mainBytes.size();
    for (size_t i = 1; i < 4; ++i) writeHeader(mainBytes, i, full);
    assert(!CNvsSystem::probe());
    mainBytes.fill(0xff);
    backupMissing = true;
    assert(!CNvsSystem::probe());
    backupMissing = false;
    assert(CNvsSystem::probe());
    uint8_t num = 1;
    std::string text = "val";
    std::vector<uint8_t> blob = {1, 2};
    assert(CNvsSystem::save("key", num) == NVS_NONE && CNvsSystem::restore("key", num) == NVS_NONE);
    assert(CNvsSystem::save("key", text) == NVS_NONE && CNvsSystem::restore("key", text) == NVS_NONE);
    assert(CNvsSystem::save("key", blob) == NVS_NONE && CNvsSystem::restore("key", blob) == NVS_NONE);
    json response, clear = {{"nvs", {{"clear", true}}}};
    CNvsSystem::command(clear, response);
    assert(response["nvs"].contains("error"));
    assert(nvsCalls == 0 && opens == 0 && nvsErase == 0);
    mainInit = ESP_ERR_NVS_NO_FREE_PAGES;
    backupInit = ESP_ERR_NVS_NEW_VERSION_FOUND;
    assert(CNvsSystem::init());
    assert(nvsCalls == 4 && nvsErase == 2);
    assert(CNvsSystem::save("key", num) == NVS_MAIN);
    mainInit = ESP_ERR_NVS_NO_FREE_PAGES;
    assert(!CNvsSystem::init(false) && nvsErase == 2);
    mainInit = ESP_OK;
    backupInit = ESP_ERR_NVS_NEW_VERSION_FOUND;
    assert(!CNvsSystem::init(false) && nvsErase == 2);
    std::puts("PASS NVS raw probe, API write guards, and selectable erase fallback");

    mountStatus = ESP_FAIL;
    assert(!CLittlefsSystem::probe());
    assert(!mounted && formats == 0 && recoveries == 0 && unregisters == 0);
    assert(!CLittlefsSystem::endTransaction());
    mountStatus = ESP_OK;
    infoStatus = ESP_FAIL;
    assert(!CLittlefsSystem::probe());
    assert(!mounted && unregisters == 1 && formats == 0 && recoveries == 0);
    infoStatus = ESP_OK;
    usedSize = fsPart.size;
    assert(!CLittlefsSystem::probe());
    assert(!mounted && unregisters == 2 && formats == 0 && recoveries == 0);
    usedSize = 1024;
    assert(CLittlefsSystem::probe());
    assert(mounted && readonly && formats == 0 && recoveries == 0);
    assert(CLittlefsSystem::getFreeSize(true) == fsPart.size - usedSize);
    assert(!CLittlefsSystem::endTransaction() && CLittlefsSystem::clearDir("/spiffs") == 0);
    assert(!CLittlefsSystem::writeBuffer("/spiffs/blocked", &num, 1));
    json cmd = {{"spiffs", {{"trans", "cancel"}}}};
    CLittlefsSystem::command(cmd, response);
    assert(response["spiffs"].contains("error"));
    unmountStatus = ESP_FAIL;
    assert(!CLittlefsSystem::init());
    assert(mounted && readonly && registers == 4 && recoveries == 0);
    unmountStatus = ESP_OK;
    assert(CLittlefsSystem::init());
    assert(mounted && !readonly && registers == 5 && unregisters == 4 && recoveries == 1 && formats == 0);
    CLittlefsSystem::free();
    infoStatus = ESP_FAIL;
    assert(CLittlefsSystem::init());
    assert(recoveries == 2 && formats == 1);
    CLittlefsSystem::free();
    expectFormat = false;
    assert(!CLittlefsSystem::init(false, false) && formats == 1 && !mounted);
    mountStatus = ESP_FAIL;
    assert(!CLittlefsSystem::init(false, false) && formats == 1 && !mounted);
    std::puts("PASS LittleFS read-only probe, ordered remount, and selectable format fallback");

    // Successful trial retains both writable SDK objects, but no public
    // mutations or underlying writes can happen before the simulated VALID.
    backupInit = ESP_OK;
    mountStatus = ESP_OK;
    infoStatus = ESP_OK;
    const int beforeMount = registers, beforeUnmount = unregisters;
    const int beforeNvs = nvsCalls, beforeRecovery = recoveries;
    CStorageTrial::protect();
    assert(CStorageTrial::clean());
    assert(CNvsSystem::prepareTrial() && CLittlefsSystem::prepareTrial());
    assert(CStorageTrial::clean() && mounted && !readonly);
    assert(CNvsSystem::save("key", num) == NVS_NONE);
    assert(!CLittlefsSystem::writeBuffer("/spiffs/blocked", &num, 1));
    assert(registers == beforeMount + 1 && unregisters == beforeUnmount);
    assert(nvsCalls == beforeNvs + 2 && recoveries == beforeRecovery);
    assert(__wrap_esp_partition_write(&otaData, 0, &num, 1) == ESP_OK);
    assert(CStorageTrial::clean() && actualWrites == 1);

    // No second init or remount (nor transaction recovery) on activation.
    CStorageTrial::release();
    CNvsSystem::activateTrial();
    CLittlefsSystem::activateTrial();
    assert(CNvsSystem::save("key", num) == NVS_MAIN);
    assert(CLittlefsSystem::endTransaction());
    assert(registers == beforeMount + 1 && unregisters == beforeUnmount && nvsCalls == beforeNvs + 2);
    assert(__wrap_esp_partition_write_raw(&mainPart, 0, &num, 1) == ESP_OK);
    assert(actualWrites == 2);
    CLittlefsSystem::free();

    // The guard records -- and blocks -- repair attempts even when the
    // underlying initialization returns OK. There cannot be a VALID then.
    nvsRepairsDuringInit = true;
    CStorageTrial::protect();
    assert(!CNvsSystem::prepareTrial() && !CStorageTrial::clean());
    CStorageTrial::protect(); // Do not reset the sticky violation.
    assert(!CStorageTrial::clean() && actualWrites == 2 && nvsErase == 2);
    assert(__wrap_esp_partition_write_raw(&backupPart, 0, &num, 1) == ESP_ERR_NOT_ALLOWED);
    assert(CNvsSystem::save("key", num) == NVS_NONE);
    nvsRepairsDuringInit = false;
    CStorageTrial::release(); // Reset the mock guard between cases.
    fsRepairsDuringMount = true;
    CStorageTrial::protect();
    assert(!CLittlefsSystem::prepareTrial() && !CStorageTrial::clean());
    assert(!mounted && actualWrites == 2 && formats == 1);

    // An abandoned pre-commit file must not get picked up by a later transaction.
    fsRepairsDuringMount = false;
    CStorageTrial::release();
    CStorageTrial::protect();
    hasStagedFile = true;
    assert(!CLittlefsSystem::prepareTrial() && !mounted);
    assert(CStorageTrial::clean() && actualWrites == 2);
    hasStagedFile = false;
    hasReadError = true;
    assert(!CLittlefsSystem::prepareTrial() && !mounted);
    assert(CStorageTrial::clean() && actualWrites == 2);
    std::puts("PASS writable trial startup, sticky flash write barrier, and activation without a remount");
}
