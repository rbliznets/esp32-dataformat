/*!
    \file
    \brief Class for detecting JSON string from byte stream.
    \authors Bliznets R.A. (r.bliznets@gmail.com)
    \version 1.0.0.0
    \date 18.04.2022
*/

#include "CJsonReadStream.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <algorithm>

static const char *TAG = "json";

/**
 * @brief Constructor for CJsonReadStream class
 * @param max_size Maximum buffer size for storing incomplete JSON objects
 * @param auto_free Automatic buffer memory deallocation flag
 * @param resync Restart on "{number}" found inside incomplete JSON object
 * @param abort_byte Optional out-of-band byte (0 disables)
 * @param allow_cbor Enable framed CBOR (0xFE + uint16_be len + CBOR) alongside JSON
 */
CJsonReadStream::CJsonReadStream(uint16_t max_size, bool auto_free, bool resync, uint8_t abort_byte, bool allow_cbor)
    : mSize(max_size), mFree(auto_free), mResync(resync), mAbortByte(abort_byte), mAllowCbor(allow_cbor)
{
}

/**
 * @brief Destructor for CJsonReadStream class
 * Frees memory and clears the list of found JSON strings
 */
CJsonReadStream::~CJsonReadStream()
{
    free();
    mStrings.clear();
}

/**
 * @brief Free buffer memory
 * Frees allocated memory for temporary buffer storing incomplete JSON objects
 */
void CJsonReadStream::free()
{
    if (mBuf != nullptr)
    {
        heap_caps_free(mBuf);
        mBuf = nullptr;
    }
    mCount = 0;
    mMark = 0;
    mBufIndex = 0;
    mOverflow = false;
    mCborState = ECborState::None;
    mCborLen = 0;
    mCborRemaining = 0;
#ifdef CONFIG_DATAFORMAT_JSON_STRING_AWARE
    mInString = false;
    mEscape = false;
#endif
}

/**
 * @brief Append part of the current JSON object to the buffer
 * @param data Pointer to data
 * @param size Data size in bytes
 *
 * If the object does not fit into the buffer, it is marked as overflowed: the rest of it
 * is skipped and the whole object is dropped when its closing brace is found.
 * Partial copy would glue the head and the tail of the object into a valid-looking JSON string.
 */
void CJsonReadStream::append(const uint8_t *data, int size)
{
    if (mOverflow || size <= 0)
        return;

    if (mBuf == nullptr)
    {
#ifdef CONFIG_DATAFORMAT_BUFFERS_INPSRAM
        mBuf = (uint8_t *)heap_caps_malloc(mSize + 1, MALLOC_CAP_SPIRAM);
#else
        mBuf = (uint8_t *)heap_caps_malloc(mSize + 1, MALLOC_CAP_DEFAULT);
#endif
        mBufIndex = 0;
        if (mBuf == nullptr)
        {
            ESP_LOGW(TAG, "no memory for %d bytes, json dropped", mSize + 1);
            mOverflow = true;
            return;
        }
    }

    if ((mBufIndex + size) > mSize)
    {
        ESP_LOGW(TAG, "datasize %d > bufsize %d, json dropped", (mBufIndex + size), mSize);
        mOverflow = true;
        return;
    }

    std::memcpy(&mBuf[mBufIndex], data, size);
    mBufIndex = static_cast<uint16_t>(mBufIndex + size);
}

void CJsonReadStream::pushFrame(std::string frame, bool isCbor)
{
    if (mStrings.size() >= kMaxQueuedStrings)
    {
        ESP_LOGW(TAG, "json queue limit (%u) reached, dropping oldest frame",
                 static_cast<unsigned>(mStrings.size()));
        mStrings.pop_front();
    }
    mStrings.push_back(SFrame{std::move(frame), isCbor});
}

/**
 * @brief Add data to stream and search for JSON objects
 * @param data Pointer to byte array data
 * @param size Data size in bytes
 * @return true if incomplete JSON object found, false if all objects are complete
 *
 * Function analyzes byte stream, tracks balance of opening and closing curly braces
 * to extract complete JSON objects. Incomplete objects are saved to temporary buffer.
 * An object longer than mSize is dropped entirely.
 */
bool CJsonReadStream::add(uint8_t *data, uint16_t size)
{
    if (data == nullptr || size == 0)
        return (mCount != 0) || (mCborState != ECborState::None);

    int start = -1; // Index of current JSON object start in data (-1 - started in previous data)
    int i;

    // Process each byte of data
    for (i = 0; i < size; i++)
    {
        if (mCborState != ECborState::None)
        {
            if (mCborState == ECborState::LenHi)
            {
                mCborLen = static_cast<uint16_t>(static_cast<uint16_t>(data[i]) << 8);
                mCborState = ECborState::LenLo;
                continue;
            }
            if (mCborState == ECborState::LenLo)
            {
                mCborLen = static_cast<uint16_t>(mCborLen | data[i]);
                if (mCborLen == 0)
                {
                    // Keepalive frame (0xFE 0x00 0x00)
                    mCborState = ECborState::None;
                }
                else
                {
                    mBufIndex = 0;
                    mCborRemaining = mCborLen;
                    if (mCborLen > mSize)
                    {
                        ESP_LOGW(TAG, "cbor datasize %u > bufsize %u, frame dropped",
                                 static_cast<unsigned>(mCborLen), static_cast<unsigned>(mSize));
                        mOverflow = true;
                    }
                    else
                    {
                        mOverflow = false;
                    }
                    mCborState = ECborState::Payload;
                }
                continue;
            }
            // ECborState::Payload
            const size_t avail = static_cast<size_t>(size - i);
            const size_t take = std::min<size_t>(avail, mCborRemaining);
            if (!mOverflow)
                append(&data[i], static_cast<int>(take));
            mCborRemaining = static_cast<uint16_t>(mCborRemaining - take);
            i += static_cast<int>(take) - 1;
            if (mCborRemaining == 0)
            {
                if (!mOverflow && (mBuf != nullptr))
                {
                    pushFrame(std::string(reinterpret_cast<const char *>(mBuf), mBufIndex), true);
                }
                mBufIndex = 0;
                mOverflow = false;
                mCborLen = 0;
                mCborState = ECborState::None;
            }
            continue;
        }
        if (mAbortByte != 0 && data[i] == mAbortByte)
        {
            // An unescaped control byte cannot be part of a valid JSON string.
            // Keep already queued frames, then notify the caller to drop its pending CRC.
            free();
            start = -1;
            pushFrame(std::string(1, static_cast<char>(mAbortByte)));
            continue;
        }
        if (mCount == 0)
        {
            // Looking for start of new JSON object
            if (data[i] == '{')
            {
                mCount++;  // Increment bracket counter
                start = i; // Remember start position
                mBufIndex = 0;
                mOverflow = false;
#ifdef CONFIG_DATAFORMAT_JSON_STRING_AWARE
                mInString = false;
                mEscape = false;
#endif
            }
            else if (mAllowCbor && (data[i] == kCborFrameMagic))
            {
                mCborState = ECborState::LenHi;
                mCborLen = 0;
                mCborRemaining = 0;
                mBufIndex = 0;
                mOverflow = false;
            }
        }
        else
        {
#ifdef CONFIG_DATAFORMAT_JSON_STRING_AWARE
            // String contents cannot change brace balance or start a CRC resync marker.
            if (mInString)
            {
                if (mEscape)
                    mEscape = false;
                else if (data[i] == '\\')
                    mEscape = true;
                else if (data[i] == '"')
                    mInString = false;
                continue;
            }
            if (data[i] == '"')
            {
                mInString = true;
                mMark = 0;
                continue;
            }
#endif
            // Inside JSON object - track bracket balance
            if (data[i] == '{')
            {
                mCount++;                // Nested objects
                mMark = mResync ? 1 : 0; // Possible start of "{number}"
            }
            else if ((mMark != 0) && (mMark < (sizeof(mMarkBuf) - 1)) && (data[i] >= '0') && (data[i] <= '9'))
            {
                mMarkBuf[mMark++] = data[i];
            }
            else if ((mMark > 1) && (data[i] == '}'))
            {
                // "{number}" is never a part of JSON object: the sender has started a new frame.
                // The incomplete object is dropped, the number is returned as a complete string.
                mMarkBuf[0] = '{';
                mMarkBuf[mMark] = '}';
                pushFrame(std::string(mMarkBuf, mMark + 1));
                mMark = 0;
                mCount = 0;
                mBufIndex = 0;
                mOverflow = false;
                start = -1;
            }
            else if (data[i] == '}')
            {
                mMark = 0;
                mCount--; // Closing bracket

                // If object is complete (bracket balance = 0)
                if (mCount == 0)
                {
                    // Object either completely contained in current data or started in previous data
                    if (start != -1)
                        append(&data[start], i - start + 1);
                    else
                        append(data, i + 1);

                    if (!mOverflow)
                    {
                        mBuf[mBufIndex] = 0; // Add string terminator
                        pushFrame(std::string(reinterpret_cast<const char *>(mBuf), mBufIndex));
                    }
                    mBufIndex = 0;
                    mOverflow = false;
                    start = -1;
                }
            }
            else
            {
                mMark = 0;
            }
        }
    }

    // Save incomplete JSON object to temporary buffer
    if (mCount != 0)
    {
        if (start != -1)
            append(&data[start], size - start); // Object start found in current data
        else
            append(data, size); // Continuation of previously started object
    }
    else if (mCborState == ECborState::None)
    {
        // All objects completed - free buffer if needed
        if (mFree && (mBuf != nullptr))
        {
            heap_caps_free(mBuf);
            mBuf = nullptr;
        }
    }

    return (mCount != 0) || (mCborState != ECborState::None); // Return true if there are incomplete frames
}

/**
 * @brief Get next found JSON string
 * @param str Reference to string where result will be written
 * @return true if string obtained, false if queue is empty
 *
 * Function extracts first found JSON string from queue and removes it from list.
 */
bool CJsonReadStream::get(std::string &str)
{
    bool isCbor = false;
    return get(str, isCbor);
}

bool CJsonReadStream::get(std::string &str, bool &isCbor)
{
    if (mStrings.size() != 0)
    {
        str = std::move(mStrings.front().data);
        isCbor = mStrings.front().isCbor;
        mStrings.pop_front();
        return true;
    }
    else
    {
        isCbor = false;
        return false;
    }
}
