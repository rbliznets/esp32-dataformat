/*!
    \file
    \brief Class for working with PSRAM buffer.
    \authors Bliznets R.A. (r.bliznets@gmail.com)
    \version 1.2.0.0
    \date 21.02.2024
*/

#include "CBufferSystem.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "COTASystem.h"
#include "CSpiffsSystem.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

static const char *TAG = "buf";

static bool getBufferLayout(const json &request, uint64_t size, uint16_t &part, uint16_t &lastPart)
{
    uint64_t partSize = BUF_PART_SIZE;
    const auto requested = request.find("part");
    if (requested != request.end())
    {
        if (!requested->is_number_integer() ||
            (!requested->is_number_unsigned() && requested->get<int64_t>() <= 0))
            return false;
        partSize = requested->get<uint64_t>();
    }
    if (size == 0 || size > UINT32_MAX || partSize == 0 || partSize > UINT16_MAX)
        return false;
    const uint64_t last = (size - 1) / partSize;
    if (last > UINT16_MAX)
        return false; // Receive packets use a 16-bit part number.
    part = static_cast<uint16_t>(partSize);
    lastPart = static_cast<uint16_t>(last);
    return true;
}

/**
 * @brief Initialize buffer with specified size
 * @param size Buffer size in bytes
 * @return true if initialization successful, false on error
 */
bool CBufferSystem::init(uint32_t size)
{
    // Free memory if buffer was already created
    free();

#ifdef CONFIG_DATAFORMAT_BUFFERS_INPSRAM
    // Allocate memory in PSRAM (external memory)
    mBuffer = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
#else
    // Allocate memory in regular heap
    mBuffer = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_DEFAULT);
#endif

    if (mBuffer != nullptr)
    {
        mSize = size;
        return true;
    }
    else
        return false;
}

/**
 * @brief Free buffer memory
 */
void CBufferSystem::free()
{
    if (mBuffer != nullptr)
    {
        // Free buffer
        heap_caps_free(mBuffer);
        mBuffer = nullptr;

        // Free parts flags array
        if (mParts != nullptr)
        {
            delete[] mParts;
            mParts = nullptr;
        }
    }
}

/**
 * @brief Process commands for buffer operations
 * @param cmd JSON command
 * @param answer JSON response
 * @param cancel operation cancellation flag
 */
void CBufferSystem::command(json &cmd, json &answer, bool &cancel)
{
    cancel = false;

    // Check if buffer command exists
    if (cmd.contains("buf"))
    {
        answer["buf"] = json::object();

        // Buffer creation command
        if (cmd["buf"].contains("create") && cmd["buf"]["create"].is_number_unsigned())
        {
            const auto size = cmd["buf"]["create"].get<uint64_t>();
            uint16_t part, lastPart;
            if (!getBufferLayout(cmd["buf"], size, part, lastPart))
            {
                answer["buf"]["error"] = "Invalid buffer size or part";
            }
            else if (init(static_cast<uint32_t>(size)))
            {
                mPart = part;
                mLastPart = lastPart;

                // Create array of flags to track filled parts
                mParts = new uint8_t[mLastPart + 1];
                std::memset(mParts, 0, mLastPart + 1);

                mRead = false;

                std::string str = "Buf was created ";
                str += std::to_string(mSize) + "(" + std::to_string(mPart) + ")";
                answer["buf"]["ok"] = str;
            }
            else
            {
                std::string str = "Buf wasn't created ";
                str += std::to_string(size);
                answer["buf"]["error"] = str;
            }
        }
        // Buffer status check command
        else if (cmd["buf"].contains("check"))
        {
            if (mParts == nullptr)
            {
                answer["buf"]["error"] = "Buf wasn't created";
            }
            else
            {
                // Form list of unfilled parts
                answer["buf"]["empty"] = json::array();
                for (int i = 0; i <= mLastPart; i++)
                {
                    if (mParts[i] == 0)
                    {
                        answer["buf"]["empty"] += std::to_string(i);
                    }
                }
                answer["buf"]["size"] = mSize;
                answer["buf"]["part"] = mPart;
            }
        }
        // Write buffer to file command
        else if (cmd["buf"].contains("wr") && cmd["buf"]["wr"].is_string())
        {
            if (mBuffer == nullptr)
            {
                answer["buf"]["error"] = "Buf wasn't created";
            }
            else
            {
                std::string fname = cmd["buf"]["wr"].template get<std::string>();
                std::string str = "/spiffs/" + fname;

                // Write buffer to SPIFFS file
                if (!CSpiffsSystem::writeBuffer(str.c_str(), mBuffer, mSize))
                {
                    answer["buf"]["error"] = "Failed to write to file " + fname;
                }
                else
                {
                    // Optionally free buffer after writing
                    if (cmd["buf"].contains("free"))
                        free();
                    answer["buf"]["ok"] = "file " + fname + " was saved";
                }
            }
        }
        // OTA update from buffer command
        else if (cmd["buf"].contains("ota"))
        {
            if (mBuffer == nullptr || mParts == nullptr)
            {
                answer["buf"]["error"] = "Buf wasn't created";
            }
            else if (!mRead && std::find(mParts, mParts + mLastPart + 1, uint8_t{0}) != mParts + mLastPart + 1)
            {
                // For an uploaded buffer the flags indicate received parts. For a file-loaded
                // buffer they only track unread parts; getData() does not erase the file bytes.
                answer["buf"]["error"] = "Buf is incomplete";
            }
            else
            {
                answer["buf"] = COTASystem::update(mBuffer, mSize);
                if (cmd["buf"].contains("free"))
                    free();
            }
        }
        // Read buffer from file command
        else if (cmd["buf"].contains("rd") && cmd["buf"]["rd"].is_string())
        {
            std::string fname = cmd["buf"]["rd"].template get<std::string>();
            std::string str = "/spiffs/" + fname;

            // Open file for reading
            FILE *f = std::fopen(str.c_str(), "rb");
            if (f == nullptr)
            {
                ESP_LOGW(TAG, "Failed to open file %s", fname.c_str());
                answer["buf"]["error"] = "Failed to open file " + fname;
            }
            else
            {
                answer["buf"]["fr"] = fname;

                const long size = std::fseek(f, 0, SEEK_END) == 0 ? std::ftell(f) : -1;
                uint16_t part, lastPart;
                if (size <= 0 || !getBufferLayout(cmd["buf"], static_cast<uint64_t>(size), part, lastPart))
                {
                    answer["buf"]["error"] = "Invalid buffer size or part";
                }
                else if (init(static_cast<uint32_t>(size)))
                {
                    mPart = part;
                    mLastPart = lastPart;

                    // Read data from file to buffer.
                    if (std::fseek(f, 0, SEEK_SET) == 0 && std::fread(mBuffer, 1, mSize, f) == mSize)
                    {
                        // Initialize flags array - all parts filled
                        mParts = new uint8_t[mLastPart + 1];
                        std::memset(mParts, 1, mLastPart + 1);
                        answer["buf"]["ok"] = "buffer was loaded from " + fname;
                        answer["buf"]["size"] = mSize;
                        answer["buf"]["part"] = mPart;
                        mRead = true;
                    }
                    else
                    {
                        free();
                        answer["buf"]["error"] = "Failed to read file " + fname;
                    }
                }
                else
                {
                    answer["buf"]["error"] = "Buf wasn't created " + std::to_string(size);
                }
                std::fclose(f);
            }
        }
        // Free buffer command
        else if (cmd["buf"].contains("free"))
        {
            if (mBuffer == nullptr)
            {
                answer["buf"]["error"] = "Buf wasn't created";
            }
            else
            {
                free();
                answer["buf"]["ok"] = "buffer was deleted";
            }
        }
        // Cancel with buffer free command
        else if (cmd["buf"].contains("cancel"))
        {
            if (mBuffer == nullptr)
            {
                answer["buf"]["error"] = "Buf wasn't created";
            }
            else
            {
                free();
                answer["buf"]["ok"] = "buffer was deleted";
                cancel = true;
            }
        }
    }
}

/**
 * @brief Add data to buffer
 * @param data pointer to data (first 2 bytes are part number)
 * @param size data size
 */
void CBufferSystem::addData(uint8_t *data, uint32_t size)
{
    if (mBuffer == nullptr || mParts == nullptr)
    {
        ESP_LOGE(TAG, "mBuffer == null");
        return;
    }
    if (data == nullptr || size < 2)
    {
        ESP_LOGE(TAG, "missing part number");
        return;
    }
    const uint16_t part = static_cast<uint16_t>(data[0] + data[1] * 256);
    if (part > mLastPart)
    {
        ESP_LOGE(TAG, "part %d > %d", part, mLastPart);
        return;
    }
    const uint32_t offset = static_cast<uint32_t>(part) * mPart;
    const uint32_t bytes = part < mLastPart ? mPart : mSize - offset;
    if (size - 2 != bytes)
    {
        ESP_LOGE(TAG, "size %lu != %lu for %d", static_cast<unsigned long>(size - 2),
                 static_cast<unsigned long>(bytes), part);
        return;
    }
    std::memcpy(mBuffer + offset, data + 2, bytes);
    if (mParts[part] != 0)
        ESP_LOGW(TAG, "rewrite part %d", part);
    mParts[part] = 1;
}

/**
 * @brief Get data from buffer by parts
 * @param size returned data size
 * @param index part number
 * @return pointer to data or nullptr if no data available
 */
uint8_t *CBufferSystem::getData(uint32_t &size, uint16_t &index)
{
    uint8_t *res = nullptr;

    // Check if buffer is loaded and parts array exists
    if (mRead && (mParts != nullptr))
    {
        // Find first filled part
        for (uint32_t i = 0; i <= mLastPart; ++i)
        {
            if (mParts[i] == 1)
            {
                mParts[i] = 0; // Mark part as read
                const uint32_t offset = i * mPart;
                size = i < mLastPart ? mPart : mSize - offset;
                res = mBuffer + offset;
                index = static_cast<uint16_t>(i);
                break;
            }
        }
    }
    return res;
}