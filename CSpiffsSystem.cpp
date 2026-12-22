/*!
    \file
    \brief Class for working with SPIFFS.
    \authors Bliznets R.A. (r.bliznets@gmail.com)
    \version 1.4.0.0
    \date 12.12.2023
    \details Implementation of methods for working with SPIFFS file system on ESP32.
             Includes functions for initialization, file management and transactions.
*/

#include "CSpiffsSystem.h"
#include "CJsonReadStream.h"
#include "esp_spiffs.h"
#include "esp_log.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <ctime>
#include <dirent.h>
#include <string.h>
#include <stdexcept>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "esp_task_wdt.h"
#include <filesystem>

static const char *TAG = "spiffs"; ///< Tag for logging

namespace
{
std::mutex mWriteQueueMutex;

int hexNibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

bool decodeHexStrict(const std::string &hexString, std::vector<uint8_t> &out)
{
    if ((hexString.length() & 1) != 0)
        return false;
    std::vector<uint8_t> tmp(hexString.length() / 2);
    for (size_t i = 0; i < tmp.size(); ++i)
    {
        const int hi = hexNibble(hexString[2 * i]);
        const int lo = hexNibble(hexString[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        tmp[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    out = std::move(tmp);
    return true;
}

bool isValidRelativePath(const std::string &path, bool allowEmpty = false)
{
    if (path.find('\0') != std::string::npos)
        return false;
    if (path.empty())
        return allowEmpty;
    if (path.front() == '/' || path.back() == '/')
        return false;
    if (path == "$")
        return false;

    size_t pos = 0;
    while (pos < path.size())
    {
        const size_t slash = path.find('/', pos);
        const size_t segLen = (slash == std::string::npos) ? (path.size() - pos) : (slash - pos);
        if (segLen == 0)
            return false;
        const std::string_view seg(path.data() + pos, segLen);
        if (seg == "." || seg == "..")
            return false;
        if (slash == std::string::npos)
            break;
        pos = slash + 1;
    }
    return true;
}

#if (CONFIG_SPIFFS_USE_MTIME == 1)
bool toLocalTm(time_t t, struct tm &out)
{
#if defined(_WIN32)
    return localtime_s(&out, &t) == 0;
#else
    return localtime_r(&t, &out) != nullptr;
#endif
}
#endif
} // namespace

// Static list of SPIFFS event handlers
// Stores pointers to functions that will be called at the beginning/end of write operations
// Used to notify external modules about file system state
std::list<onSpiffsWork *> CSpiffsSystem::mWriteQueue;

/*!
 * @brief Call all registered event handlers
 * @param lock true - start transaction (write), false - end transaction
 *
 * Sequentially calls each handler from mWriteQueue with the passed flag
 * Guarantees calling all unique handlers (without duplication)
 *
 * \note Method blocks access to file system until all calls are completed
 * \warning Should not be used inside event handlers
 */
void CSpiffsSystem::writeEvent(bool lock)
{
    std::vector<onSpiffsWork *> snapshot;
    {
        std::lock_guard<std::mutex> guard(mWriteQueueMutex);
        snapshot.assign(mWriteQueue.begin(), mWriteQueue.end());
    }
    for (auto const &event : snapshot)
    {
        event(lock);
    }
}

/*!
 * @brief Register new event handler
 * @param event Pointer to handler function
 *
 * Adds function to mWriteQueue list only if it doesn't exist yet
 * Prevents handler duplication
 *
 * \note Uniqueness check is performed before adding
 * \warning Must ensure handler memory is properly freed
 */
void CSpiffsSystem::addWriteEvent(onSpiffsWork *event)
{
    if (event == nullptr)
        return;

    std::lock_guard<std::mutex> guard(mWriteQueueMutex);
    // Check for handler presence in list before adding
    for (auto &e : mWriteQueue)
    {
        if (e == event)
        {
            return; // Handler already exists - exit
        }
    }
    mWriteQueue.push_back(event);
}

/*!
 * @brief Remove event handler
 * @param event Pointer to handler function
 *
 * Removes all occurrences of specified handler from mWriteQueue list
 * Uses safe removal with std::erase_if
 *
 * \note Method guarantees removal of all handler duplicates
 * \warning After removal, handler memory must be properly freed
 */
void CSpiffsSystem::removeWriteEvent(onSpiffsWork *event)
{
    std::lock_guard<std::mutex> guard(mWriteQueueMutex);
    // Remove all occurrences of handler from list
    std::erase_if(mWriteQueue, [event](const auto &item)
                  { return item == event; });
}

/*!
 * @brief Initialize SPIFFS file system
 * @param check File system integrity check flag (true - check, false - don't check)
 * @return true - if initialization was successful, otherwise false
 *
 * Performs the following actions:
 * 1. Register SPIFFS in Virtual File System (VFS)
 * 2. Check file system integrity (when check=true)
 * 3. Get and log partition information
 * 4. Restore file system if necessary
 *
 * \note When check=true performs long operation (may cause Watchdog timeout)
 * \warning Formatting file system will result in loss of all data
 */
bool CSpiffsSystem::init(bool check)
{
    // SPIFFS mount configuration
    // - base_path: root directory for SPIFFS access
    // - max_files: maximum number of simultaneously opened files
    // - format_if_mount_failed: automatic formatting on mount failure
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = nullptr,
        .max_files = 15,
        .format_if_mount_failed = true};

    // Register SPIFFS in VFS
    // Returns ESP_OK on successful registration
    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK)
    {
        // Handle mount errors
        if (ret == ESP_FAIL)
        {
            ESP_LOGE(TAG, "Failed to mount or format filesystem");
        }
        else if (ret == ESP_ERR_NOT_FOUND)
        {
            ESP_LOGE(TAG, "Failed to find SPIFFS partition");
        }
        else
        {
            ESP_LOGE(TAG, "Failed to initialize SPIFFS (%s)", esp_err_to_name(ret));
        }
        return false;
    }

    // Additional transaction completion check
    check |= endTransaction(true);

    // Check file system integrity
    if (check)
    {
        // Warning about long operation when Watchdog is enabled
#ifdef CONFIG_ESP_TASK_WDT_INIT
        ESP_LOGW(TAG, "Long time operation, but WD is enabled.");
#endif
        ESP_LOGI(TAG, "SPIFFS checking...");
        // Check partition integrity
        ret = esp_spiffs_check(conf.partition_label);
        if (ret != ESP_OK)
        {
            ESP_LOGE(TAG, "SPIFFS_check() failed (%s)", esp_err_to_name(ret));
            esp_vfs_spiffs_unregister(conf.partition_label);
            return false;
        }
        else
        {
            ESP_LOGI(TAG, "SPIFFS_check() successful");
            // Garbage collection to free space
            esp_spiffs_gc(conf.partition_label, 128000);
        }
    }

    // Get partition information
    size_t total = 0, used = 0;
    ret = esp_spiffs_info(conf.partition_label, &total, &used);
    if (ret != ESP_OK)
    {
        // Warning about long operation when Watchdog is enabled
#ifdef CONFIG_ESP_TASK_WDT_INIT
        ESP_LOGW(TAG, "Long time operation, but WD is enabled.");
#endif
        // Attempt recovery through formatting
        ESP_LOGE(TAG, "Failed to get SPIFFS partition information (%s). Formatting...", esp_err_to_name(ret));
        ret = esp_spiffs_format(conf.partition_label);
        if (ret != ESP_OK)
        {
            esp_vfs_spiffs_unregister(conf.partition_label);
            return false;
        }
        return true;
    }
    else
    {
        // Log partition size
        ESP_LOGI(TAG, "Partition size: total: %d, used: %d", total, used);
    }
    return true;
}

/*!
 * @brief Free SPIFFS resources
 *
 * Performs the following actions:
 * 1. Unregister SPIFFS from VFS system
 * 2. Free associated resources
 *
 * \note After calling this method, access to file system is impossible
 * \warning Must ensure all files are closed before calling
 */
void CSpiffsSystem::free()
{
    // Unregister SPIFFS
    // nullptr indicates unregistration of all partitions
    esp_vfs_spiffs_unregister(nullptr);
}

/*!
 * @brief End file system transaction
 * @return true - if file system recheck is required, otherwise false
 *
 * Processes special transaction files:
 * - Files with suffix "$" - contain temporary data for renaming
 * - Files with suffix "!" - contain data for deletion
 *
 * Algorithm:
 * 1. Opens SPIFFS root directory
 * 2. Checks for active transaction marker "$"
 * 3. Without marker:
 *    - Deletes remaining temporary files ($ and !)
 *    - Performs integrity recovery
 * 4. With marker:
 *    - Completes transaction (rename and delete)
 *    - Removes transaction marker
 *
 * \note Recursive call handles remaining artifacts
 * \warning Method modifies file system - don't use in critical sections
 */
bool CSpiffsSystem::endTransaction(bool log)
{
    struct dirent *entry;
    DIR *dp;
    bool res = false;

    // Open SPIFFS root directory
    dp = opendir("/spiffs");
    if (dp == nullptr)
    {
        ESP_LOGE(TAG, "Failed to open dir /spiffs");
        res = true; // File system check required due to open error
    }
    else
    {
        std::string str = "/spiffs/";
        std::vector<std::string> files;
        while ((entry = readdir(dp)) != nullptr)
        {
            std::string fname = entry->d_name;
            if (fname.empty() || fname == "." || fname == "..")
                continue;
            struct stat st;
            if (stat((str + fname).c_str(), &st) == 0 && S_ISDIR(st.st_mode))
                continue;
            files.push_back(std::move(fname));
        }
        closedir(dp);

        // Check for active transaction marker ($)
        FILE *f = std::fopen("/spiffs/$", "r");
        if (f == nullptr)
        {
            // Recovery mode: process remaining artifacts
            for (const auto &fname : files)
            {
                // Delete temporary files with suffix $
                if (!fname.empty() && fname.back() == '$')
                {
                    res = true; // File system was modified
                    if (log)
                        ESP_LOGW(TAG, "remove %s", (str + fname).c_str());
                    std::remove((str + fname).c_str());
                }
                // Delete temporary files with suffix !
                else if (!fname.empty() && fname.back() == '!')
                {
                    res = true; // File system was modified
                    if (log)
                        ESP_LOGW(TAG, "remove %s", (str + fname).c_str());
                    std::remove((str + fname).c_str());
                }
            }
        }
        else
        {
            // Active transaction detected - complete operations
            std::fclose(f);
            bool allOk = true;

            // Phase 1: process files with suffix ! (delete)
            for (const auto &fname : files)
            {
                if ((fname.length() > 1) && (fname.back() == '!'))
                {
                    std::string fname2 = fname.substr(0, fname.length() - 1);

                    // Delete original file
                    if (log)
                        ESP_LOGI(TAG, "remove %s", (str + fname2).c_str());
                    if (std::remove((str + fname2).c_str()) != 0 && errno != ENOENT)
                    {
                        ESP_LOGE(TAG, "Failed to remove file %s", fname2.c_str());
                        allOk = false;
                    }

                    // Delete temporary file
                    if (log)
                        ESP_LOGI(TAG, "remove %s", (str + fname).c_str());
                    if (std::remove((str + fname).c_str()) != 0 && errno != ENOENT)
                    {
                        ESP_LOGE(TAG, "Failed to remove file %s",
                                 fname.c_str());
                        allOk = false;
                    }
                }
            }

            // Phase 2: process files with suffix $ (rename)
            for (const auto &fname : files)
            {
                if ((fname.length() > 1) && (fname.back() == '$'))
                {
                    std::string fname2 = fname.substr(0, fname.length() - 1);

                    // Delete original file before rename
                    if (log)
                        ESP_LOGI(TAG, "remove %s", (str + fname2).c_str());
                    if (std::remove((str + fname2).c_str()) != 0 && errno != ENOENT)
                    {
                        ESP_LOGE(TAG, "Failed to remove file %s", fname2.c_str());
                        allOk = false;
                        continue;
                    }

                    // Rename temporary file
                    if (log)
                        ESP_LOGI(TAG, "rename %s", (str + fname).c_str());
                    if (std::rename((str + fname).c_str(), (str + fname2).c_str()) != 0)
                    {
                        ESP_LOGE(TAG, "Failed to rename file %s to %s",
                                 fname.c_str(), fname2.c_str());
                        allOk = false;
                    }
                }
            }

            // Remove transaction marker only if all operations succeeded
            if (allOk)
            {
                if (log)
                    ESP_LOGI(TAG, "remove /spiffs/$");
                if (std::remove("/spiffs/$") != 0 && errno != ENOENT)
                {
                    ESP_LOGE(TAG, "Failed to remove /spiffs/$");
                }
            }
            else
            {
                ESP_LOGE(TAG, "Transaction incomplete, keeping /spiffs/$");
            }
            res = true;
        }
    }
    return res; // true - if changes require checking
}

/*!
 * @brief Write buffer data to file
 * @param fileName File name for writing
 * @param data Pointer to data for writing
 * @param size Data size in bytes
 * @return true - if write was successful, otherwise false
 *
 * Performs atomic write operation with file system locking:
 * 1. Notify event handlers about start of transaction
 * 2. Open file in append mode
 * 3. Perform data write
 * 4. Notify event handlers about end of transaction
 *
 * \note File opens in "a" mode for appending
 * \warning Doesn't guarantee atomicity on power failures
 */
bool CSpiffsSystem::writeBuffer(const char *fileName, uint8_t *data, uint32_t size, bool overwrite)
{
    if (fileName == nullptr || (data == nullptr && size > 0))
        return false;

    // Notify handlers about start of operation
    writeEvent(true);

    FILE *f = std::fopen(fileName, overwrite ? "wb" : "ab");
    if (f == nullptr)
    {
        // Notify handlers about end of operation
        writeEvent(false);
        ESP_LOGE(TAG, "Failed to open file %s", fileName);
        return false;
    }
    else
    {
        // Write data to file
        const bool writeOk = (size == 0) || (std::fwrite(data, 1, size, f) == size);
        const bool closeOk = (std::fclose(f) == 0);
        writeEvent(false);
        if (!writeOk || !closeOk)
        {
            ESP_LOGE(TAG, "Failed to write to file %s(%lu)", fileName, static_cast<unsigned long>(size));
            return false;
        }
        return true;
    }
}

/**
 * @brief Clears content of files in specified directory (at end of transaction)
 *
 * Function opens all files in directory and marks them for erasure at transaction end.
 * Files with extensions '!' and '$' are ignored (considered service files).
 *
 * @param dirName Path to directory whose file content needs to be cleared
 * @return uint16_t Number of successfully cleared files
 */
uint16_t CSpiffsSystem::clearDir(const char *dirName)
{
    if (dirName == nullptr)
        return 0;

    uint16_t res = 0;     // Counter for successfully cleared files
    struct dirent *entry; // Pointer to directory entry
    DIR *dp = opendir(dirName); // Open directory for reading
    if (dp != nullptr)
    {
        std::vector<std::string> files;
        std::set<std::string> transFiles;

        while ((entry = readdir(dp)) != nullptr)
        {
            std::string str = entry->d_name;
            if (str.empty() || str == "." || str == "..")
                continue;

            std::string fullPath = dirName;
            fullPath += "/" + str;
            struct stat st;
            if (stat(fullPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
                continue;

            if ((str.length() > 1) && (str.back() == '$'))
            {
                transFiles.insert(str.substr(0, str.length() - 1));
            }
            else if (!str.empty() && (str.back() != '!') && (str.back() != '$'))
            {
                files.push_back(std::move(str));
            }
        }
        closedir(dp);

        for (const auto &str : files)
        {
            if (transFiles.find(str) != transFiles.end())
                continue;

            std::string fname = dirName;
            fname += "/" + str + "!";
            FILE *f = std::fopen(fname.c_str(), "w");
            if (f != nullptr)
            {
                if (std::fclose(f) == 0)
                    res++;
            }
        }
    }

    // writeEvent(false); // Signal end of write operation
    return res; // Return number of successfully cleared files
}

/*!
 * @brief Process JSON commands for SPIFFS
 * @param cmd JSON object with command at file system root
 * @param[out] answer json with response.
 *
 * Processes the following commands:
 * - ls: Get list of files in directory
 * - rd: Read file content
 * - rm: Delete file
 * - trans: Transaction management (end/cancel)
 * - old/new: Rename file
 * - wr: Append data to file
 * - ct: Create file with text
 * - at: Append text to end of file
 * - rt: Read text file
 *
 * \note All file operations are wrapped in writeEvent() for synchronization
 */
void CSpiffsSystem::command(json &cmd, json &answer)
{
    if (cmd.contains("spiffs") && cmd["spiffs"].is_object())
    {
        answer["spiffs"] = json::object();

        // Command to get list of files in directory
        if (cmd["spiffs"].contains("ls") && cmd["spiffs"]["ls"].is_string())
        {
            std::string fname = cmd["spiffs"]["ls"].template get<std::string>();
            if (!isValidRelativePath(fname, true))
            {
                answer["spiffs"]["error"] = "Invalid path";
                return;
            }
            std::string fname2 = "/spiffs";
            answer["spiffs"]["root"] = fname;

            uint64_t offset = 0;
            bool hasCount = false;
            uint64_t count = 0;
            // Get pagination parameters
            if (cmd["spiffs"].contains("offset"))
            {
                if (!cmd["spiffs"]["offset"].is_number_unsigned())
                {
                    answer["spiffs"]["error"] = "Invalid offset";
                    return;
                }
                offset = cmd["spiffs"]["offset"].template get<uint64_t>();
            }
            if (cmd["spiffs"].contains("count"))
            {
                if (!cmd["spiffs"]["count"].is_number_unsigned())
                {
                    answer["spiffs"]["error"] = "Invalid count";
                    return;
                }
                hasCount = true;
                count = cmd["spiffs"]["count"].template get<uint64_t>();
            }

            // Form complete path
            if (fname != "")
                fname2 += "/" + fname;

            struct dirent *entry;
            DIR *dp;
            std::map<std::string, uint32_t> dirs;
            writeEvent(true); // Lock file system

            // Open directory
            dp = opendir(fname2.c_str());
            if (dp == nullptr)
            {
                writeEvent(false);
                ESP_LOGE(TAG, "Failed to open dir %s", fname2.c_str());
                answer["spiffs"]["error"] = "Failed to open dir " + fname2;
            }
            else
            {
                fname2 += "/";
                answer["spiffs"]["files"] = json::array();
                uint64_t remainingOffset = offset;
                uint64_t remainingCount = count;

                // Scan directory contents
                while ((entry = readdir(dp)) != nullptr)
                {
                    if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
                        continue;
                    char *result;
                    if ((result = std::strchr(entry->d_name, '/')) == nullptr)
                    {
                        if (remainingOffset > 0)
                        {
                            --remainingOffset;
                        }
                        else if (!hasCount || remainingCount > 0)
                        {
                            if (hasCount)
                                --remainingCount;
                            struct stat buf;
                            int res = stat((fname2 + entry->d_name).c_str(), &buf);
                            int32_t sz = -1;
                            if (res == 0)
                            {
                                sz = static_cast<int32_t>(buf.st_size);
                            }
                            json fl;
                            fl["name"] = entry->d_name;
                            fl["size"] = sz;
#if (CONFIG_SPIFFS_USE_MTIME == 1)
                            if (res == 0)
                            {
                                struct tm tmBuf;
                                char tmp[32];
                                if (toLocalTm(buf.st_mtime, tmBuf) &&
                                    std::strftime(tmp, sizeof(tmp), "%Y.%m.%d %H:%M:%S", &tmBuf) > 0)
                                {
                                    fl["modify"] = tmp;
                                }
                            }
#endif
                            answer["spiffs"]["files"].push_back(fl);
                        }
                    }
                    else
                    {
                        *result = 0;
                        fname = std::string(entry->d_name);
                        if (!dirs.contains(fname))
                        {
                            dirs[fname] = 1;
                        }
                        else
                        {
                            dirs[fname]++;
                        }
                    }
                }
                closedir(dp);
                writeEvent(false); // Unlock file system

                // Add information about subdirectories
                for (const auto &[key, value] : dirs)
                {
                    if (remainingOffset > 0)
                    {
                        --remainingOffset;
                    }
                    else if (!hasCount || remainingCount > 0)
                    {
                        if (hasCount)
                            --remainingCount;
                        json fl;
                        fl["name"] = key;
                        fl["count"] = value;
                        answer["spiffs"]["files"].push_back(fl);
                    }
                    else
                    {
                        break;
                    }
                }
            }
        }
        // Command to read binary file
        else if (cmd["spiffs"].contains("rd") && cmd["spiffs"]["rd"].is_string())
        {
            std::string fname = cmd["spiffs"]["rd"].template get<std::string>();
            if (!isValidRelativePath(fname, false))
            {
                answer["spiffs"]["error"] = "Invalid file path";
                return;
            }
            uint64_t offset = 0;
            if (cmd["spiffs"].contains("offset"))
            {
                if (!cmd["spiffs"]["offset"].is_number_unsigned())
                {
                    answer["spiffs"]["error"] = "Invalid offset";
                    return;
                }
                offset = cmd["spiffs"]["offset"].template get<uint64_t>();
            }
            if (offset > static_cast<uint64_t>(LONG_MAX))
            {
                answer["spiffs"]["error"] = "Offset out of range";
                return;
            }
            size_t size = CONFIG_DATAFORMAT_DEFAULT_DATA_SIZE / 2;
            if (cmd["spiffs"].contains("size"))
            {
                if (!cmd["spiffs"]["size"].is_number_unsigned())
                {
                    answer["spiffs"]["error"] = "Invalid size";
                    return;
                }
                const uint64_t reqSize = cmd["spiffs"]["size"].template get<uint64_t>();
                if (reqSize > static_cast<uint64_t>(CONFIG_DATAFORMAT_DEFAULT_DATA_SIZE))
                {
                    answer["spiffs"]["error"] = "Size exceeds limit";
                    return;
                }
                size = static_cast<size_t>(reqSize);
            }

            std::string str = "/spiffs/" + fname;
            std::unique_ptr<FILE, decltype(&std::fclose)> f(std::fopen(str.c_str(), "rb"), &std::fclose);

            if (!f)
            {
                ESP_LOGW(TAG, "Failed to open file %s", fname.c_str());
                answer["spiffs"]["error"] = "Failed to open file " + fname;
            }
            else
            {
                answer["spiffs"]["fr"] = fname;
                if (offset != 0)
                {
                    answer["spiffs"]["offset"] = offset;
                }
                if (std::fseek(f.get(), static_cast<long>(offset), SEEK_SET) != 0)
                {
                    answer["spiffs"]["error"] = "Failed to seek file " + fname;
                    return;
                }

                std::vector<uint8_t> data(size);
                const size_t nread = (size > 0) ? std::fread(data.data(), 1, size, f.get()) : 0;
                f.reset();

                // Convert binary data to HEX string
                static constexpr char kHex[] = "0123456789abcdef";
                str.clear();
                str.reserve(nread * 2);
                for (size_t i = 0; i < nread; i++)
                {
                    str.push_back(kHex[data[i] >> 4]);
                    str.push_back(kHex[data[i] & 0x0F]);
                }
                answer["spiffs"]["data"] = str;
            }
        }
        // Command to delete file
        else if (cmd["spiffs"].contains("rm") && cmd["spiffs"]["rm"].is_string())
        {
            std::string fname = cmd["spiffs"]["rm"].template get<std::string>();
            if (!isValidRelativePath(fname, false))
            {
                answer["spiffs"]["error"] = "Invalid file path";
                return;
            }
            std::string str = "/spiffs/" + fname;
            writeEvent(true);

            if (std::filesystem::exists(str.c_str()))
            {
                std::remove(str.c_str());
            }
            else
            {
                answer["spiffs"]["warning"] = "File do not exist";
            }
            writeEvent(false);
            answer["spiffs"]["fd"] = fname;
        }
        // Command for transaction management
        else if (cmd["spiffs"].contains("trans") && cmd["spiffs"]["trans"].is_string())
        {
            std::string fname = cmd["spiffs"]["trans"].template get<std::string>();

            if (fname == "end")
            {
                std::vector<std::string> clearDirs;
                if (cmd["spiffs"].contains("clear") && cmd["spiffs"]["clear"].is_array())
                {
                    for (auto &[key, val] : cmd["spiffs"]["clear"].items())
                    {
                        if (val.is_string())
                        {
                            std::string dir = val.template get<std::string>();
                            if (!isValidRelativePath(dir, false))
                            {
                                answer["spiffs"]["error"] = "Invalid directory path";
                                return;
                            }
                            clearDirs.push_back("/spiffs/" + dir);
                        }
                    }
                }
                writeEvent(true);
                for (const auto &dirPath : clearDirs)
                {
                    clearDir(dirPath.c_str());
                }
                FILE *f = std::fopen("/spiffs/$", "w");
                if (f == nullptr)
                {
                    // Без маркера endTransaction() отменила бы транзакцию и удалила записанные файлы '$'.
                    // Транзакция остаётся незавершённой: её можно завершить повторно или отменить.
                    writeEvent(false);
                    ESP_LOGE(TAG, "Failed to create transaction marker");
                    answer["spiffs"]["error"] = "Failed to create transaction marker";
                }
                else
                {
                    if (std::fclose(f) != 0)
                    {
                        writeEvent(false);
                        ESP_LOGE(TAG, "Failed to flush transaction marker");
                        answer["spiffs"]["error"] = "Failed to create transaction marker";
                    }
                    else
                    {
                        endTransaction();
                        writeEvent(false);
                        answer["spiffs"]["trans"] = "end";
                    }
                }
            }
            else if (fname == "cancel")
            {
                writeEvent(true);
                std::remove("/spiffs/$");
                endTransaction();
                writeEvent(false);
                answer["spiffs"]["trans"] = "cancel";
            }
            else
            {
                answer["spiffs"]["error"] = "Wrong transaction command: " + fname;
            }
        }
        // Command to rename file
        else if (cmd["spiffs"].contains("old") && cmd["spiffs"]["old"].is_string() && cmd["spiffs"].contains("new") && cmd["spiffs"]["new"].is_string())
        {
            std::string fname = cmd["spiffs"]["old"].template get<std::string>();
            std::string fname2 = cmd["spiffs"]["new"].template get<std::string>();
            if (!isValidRelativePath(fname, false) || !isValidRelativePath(fname2, false))
            {
                answer["spiffs"]["error"] = "Invalid file path";
                return;
            }
            std::string str = "/spiffs/" + fname;
            std::string str2 = "/spiffs/" + fname2;
            writeEvent(true);

            if (std::filesystem::exists(str.c_str()))
            {
                if (fname == fname2)
                {
                    writeEvent(false);
                    answer["spiffs"]["fold"] = fname;
                    answer["spiffs"]["fnew"] = fname2;
                }
                else
                {
                    if (std::filesystem::exists(str2.c_str()))
                        std::remove(str2.c_str());
                    if (std::rename(str.c_str(), str2.c_str()) != 0)
                    {
                        writeEvent(false);
                        ESP_LOGW(TAG, "Failed to rename file %s to %s", fname.c_str(), fname2.c_str());
                        answer["spiffs"]["error"] = "Failed to rename file " + fname + " to " + fname2;
                    }
                    else
                    {
                        writeEvent(false);
                        answer["spiffs"]["fold"] = fname;
                        answer["spiffs"]["fnew"] = fname2;
                    }
                }
            }
            else if (std::filesystem::exists(str2.c_str()))
            {
                writeEvent(false);
                answer["spiffs"]["warning"] = "Old file do not exist";
                answer["spiffs"]["fnew"] = fname2;
            }
            else
            {
                writeEvent(false);
                answer["spiffs"]["error"] = "Failed to rename file " + fname + " to " + fname2;
            }
        }
        // Command to write binary data to file
        else if (cmd["spiffs"].contains("wr") && cmd["spiffs"]["wr"].is_string())
        {
            std::string fname = cmd["spiffs"]["wr"].template get<std::string>();
            if (!isValidRelativePath(fname, false))
            {
                answer["spiffs"]["error"] = "Invalid file path";
                return;
            }
            std::string str = "/spiffs/" + fname;
            if (cmd["spiffs"].contains("data") && cmd["spiffs"]["data"].is_string())
            {
                uint64_t offset = 0;
                if (cmd["spiffs"].contains("offset"))
                {
                    if (!cmd["spiffs"]["offset"].is_number_unsigned())
                    {
                        answer["spiffs"]["error"] = "Invalid offset";
                        return;
                    }
                    offset = cmd["spiffs"]["offset"].template get<uint64_t>();
                }
                if (offset > static_cast<uint64_t>(LONG_MAX) ||
                    offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()))
                {
                    answer["spiffs"]["error"] = "Offset out of range";
                    return;
                }

                std::string hexString = cmd["spiffs"]["data"].template get<std::string>();
                if ((hexString.length() & 1) != 0)
                {
                    answer["spiffs"]["error"] = "Odd hex string length";
                    return;
                }
                std::vector<uint8_t> data;
                if (!decodeHexStrict(hexString, data))
                {
                    answer["spiffs"]["error"] = "Invalid hex character in string";
                    return;
                }
                writeEvent(true);
                FILE *f = std::fopen(str.c_str(), "ab");

                if (f == nullptr)
                {
                    writeEvent(false);
                    ESP_LOGW(TAG, "Failed to open file %s", fname.c_str());
                    answer["spiffs"]["error"] = "Failed to open file " + fname;
                }
                else
                {
                    long fsize = (std::fseek(f, 0, SEEK_END) == 0) ? std::ftell(f) : -1;
                    if (fsize < 0)
                    {
                        std::fclose(f);
                        writeEvent(false);
                        ESP_LOGW(TAG, "Failed to get size of file %s", fname.c_str());
                        answer["spiffs"]["error"] = "Failed to get size of file " + fname;
                        return;
                    }

                    // Truncate file if necessary
                    if (offset < static_cast<uint64_t>(fsize))
                    {
                        std::fclose(f);
                        if (truncate(str.c_str(), static_cast<off_t>(offset)) != 0)
                        {
                            writeEvent(false);
                            ESP_LOGW(TAG, "Failed to truncate file %s", fname.c_str());
                            answer["spiffs"]["error"] = "Failed to truncate file " + fname;
                            return;
                        }
                        f = std::fopen(str.c_str(), "ab");
                        if (f == nullptr)
                        {
                            writeEvent(false);
                            ESP_LOGW(TAG, "Failed to reopen file %s", fname.c_str());
                            answer["spiffs"]["error"] = "Failed to open file " + fname;
                            return;
                        }
                        fsize = static_cast<long>(offset);
                        answer["spiffs"]["rewrite"] = true;
                    }

                    // Check offset correctness
                    if (offset != static_cast<uint64_t>(fsize))
                    {
                        ESP_LOGW(TAG, "Wrong offset of file %s(%llu)", fname.c_str(), static_cast<unsigned long long>(offset));
                        answer["spiffs"]["error"] = "Wrong offset of file " + fname + "(" + std::to_string(fsize) + ")";
                        std::fclose(f);
                    }
                    else
                    {
                        // Write data to file
                        const bool writeOk = data.empty() || (std::fwrite(data.data(), 1, data.size(), f) == data.size());
                        const bool closeOk = (std::fclose(f) == 0);
                        if (!writeOk || !closeOk)
                        {
                            ESP_LOGW(TAG, "Failed to write to file %s(%d)", fname.c_str(), data.size());
                            answer["spiffs"]["error"] = "Failed to write to file " + fname;
                        }
                        else
                        {
                            answer["spiffs"]["fw"] = fname;
                            if (offset != 0)
                            {
                                answer["spiffs"]["offset"] = offset;
                            }
                            answer["spiffs"]["size"] = data.size();
                        }
                    }
                    writeEvent(false);
                }
            }
            else
            {
                answer["spiffs"]["error"] = "No data to write for " + fname;
            }
        }
        // Command to create text file
        else if (cmd["spiffs"].contains("ct") && cmd["spiffs"]["ct"].is_string() && cmd["spiffs"].contains("text") && cmd["spiffs"]["text"].is_string())
        {
            std::string fname = cmd["spiffs"]["ct"].template get<std::string>();
            if (!isValidRelativePath(fname, false))
            {
                answer["spiffs"]["error"] = "Invalid file path";
                return;
            }
            std::string fname2 = cmd["spiffs"]["text"].template get<std::string>();
            std::string str = "/spiffs/" + fname;
            writeEvent(true);
            FILE *f = std::fopen(str.c_str(), "w");

            if (f == nullptr)
            {
                writeEvent(false);
                ESP_LOGW(TAG, "Failed to open file %s", fname.c_str());
                answer["spiffs"]["error"] = "Failed to open file " + fname;
            }
            else
            {
                // Write text to file
                const bool writeOk = fname2.empty() || (std::fwrite(fname2.c_str(), 1, fname2.length(), f) == fname2.length());
                const long pos = writeOk ? std::ftell(f) : -1;
                const bool closeOk = (std::fclose(f) == 0);
                if (!writeOk || !closeOk || pos < 0)
                {
                    ESP_LOGW(TAG, "Failed to write to file %s(%d)", fname.c_str(), fname2.length());
                    answer["spiffs"]["error"] = "Failed to write to file " + fname;
                }
                else
                {
                    answer["spiffs"]["tc"] = fname;
                    answer["spiffs"]["size"] = std::to_string(pos);
                }
                writeEvent(false);
            }
        }
        // Command to append text to end of file
        else if (cmd["spiffs"].contains("at") && cmd["spiffs"]["at"].is_string() && cmd["spiffs"].contains("text") && cmd["spiffs"]["text"].is_string())
        {
            std::string fname = cmd["spiffs"]["at"].template get<std::string>();
            if (!isValidRelativePath(fname, false))
            {
                answer["spiffs"]["error"] = "Invalid file path";
                return;
            }
            std::string fname2 = cmd["spiffs"]["text"].template get<std::string>();
            std::string str = "/spiffs/" + fname;
            writeEvent(true);
            FILE *f = std::fopen(str.c_str(), "a");

            if (f == nullptr)
            {
                writeEvent(false);
                ESP_LOGW(TAG, "Failed to open file %s", fname.c_str());
                answer["spiffs"]["error"] = "Failed to open file " + fname;
            }
            else
            {
                // Append text to end of file
                const bool writeOk = fname2.empty() || (std::fwrite(fname2.c_str(), 1, fname2.length(), f) == fname2.length());
                const long pos = writeOk ? std::ftell(f) : -1;
                const bool closeOk = (std::fclose(f) == 0);
                if (!writeOk || !closeOk || pos < 0)
                {
                    ESP_LOGW(TAG, "Failed to write to file %s(%d)", fname.c_str(), fname2.length());
                    answer["spiffs"]["error"] = "Failed to write to file " + fname;
                }
                else
                {
                    answer["spiffs"]["ta"] = fname;
                    answer["spiffs"]["size"] = std::to_string(pos);
                }
                writeEvent(false);
            }
        }
        // Command to read text file
        else if (cmd["spiffs"].contains("rt") && cmd["spiffs"]["rt"].is_string())
        {
            std::string fname = cmd["spiffs"]["rt"].template get<std::string>();
            if (!isValidRelativePath(fname, false))
            {
                answer["spiffs"]["error"] = "Invalid file path";
                return;
            }
            uint64_t offset = 0;
            if (cmd["spiffs"].contains("offset"))
            {
                if (!cmd["spiffs"]["offset"].is_number_unsigned())
                {
                    answer["spiffs"]["error"] = "Invalid offset";
                    return;
                }
                offset = cmd["spiffs"]["offset"].template get<uint64_t>();
            }
            if (offset > static_cast<uint64_t>(LONG_MAX))
            {
                answer["spiffs"]["error"] = "Offset out of range";
                return;
            }
            size_t size = CONFIG_DATAFORMAT_DEFAULT_DATA_SIZE;
            if (cmd["spiffs"].contains("size"))
            {
                if (!cmd["spiffs"]["size"].is_number_unsigned())
                {
                    answer["spiffs"]["error"] = "Invalid size";
                    return;
                }
                const uint64_t reqSize = cmd["spiffs"]["size"].template get<uint64_t>();
                if (reqSize > static_cast<uint64_t>(CONFIG_DATAFORMAT_DEFAULT_DATA_SIZE))
                {
                    answer["spiffs"]["error"] = "Size exceeds limit";
                    return;
                }
                size = static_cast<size_t>(reqSize);
            }

            std::string str = "/spiffs/" + fname;
            std::unique_ptr<FILE, decltype(&std::fclose)> f(std::fopen(str.c_str(), "rb"), &std::fclose);

            if (!f)
            {
                ESP_LOGW(TAG, "Failed to open file %s", fname.c_str());
                answer["spiffs"]["error"] = "Failed to open file " + fname;
            }
            else
            {
                answer["spiffs"]["tr"] = fname;
                if (offset != 0)
                {
                    answer["spiffs"]["offset"] = offset;
                }
                if (std::fseek(f.get(), static_cast<long>(offset), SEEK_SET) != 0)
                {
                    answer["spiffs"]["error"] = "Failed to seek file " + fname;
                    return;
                }
                std::string text(size, '\0');
                const size_t nread = (size > 0) ? std::fread(text.data(), 1, size, f.get()) : 0;
                f.reset();
                text.resize(nread);

                answer["spiffs"]["text"] = text;
            }
        }
        else if (cmd["spiffs"].contains("gc") && cmd["spiffs"]["gc"].is_number_unsigned())
        {
            uint32_t free_size = cmd["spiffs"]["gc"].template get<uint32_t>();
            esp_err_t err;
            if (free_size != 0)
            {
                err = esp_spiffs_gc(nullptr, free_size);
                if (err != ESP_OK)
                {
                    if (err == ESP_ERR_NOT_FINISHED)
                        answer["spiffs"]["error"] = "gc fails to reclaim the size";
                    else
                        answer["spiffs"]["error"] = "gc failed";
                }
            }
            size_t total_bytes;
            size_t used_bytes;
            err = esp_spiffs_info(nullptr, &total_bytes, &used_bytes);
            if (err == ESP_OK)
            {
                answer["spiffs"]["total"] = total_bytes;
                answer["spiffs"]["used"] = used_bytes;
            }
        }
    }
}
