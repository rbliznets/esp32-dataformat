/*!
    \file
    \brief Class for detecting JSON string from byte stream.
    \authors Bliznets R.A. (r.bliznets@gmail.com)
    \version 1.0.0.0
    \date 18.04.2022
*/

#pragma once
#include "sdkconfig.h"

#include <cstdint>
#include <string>
#include <cstring>
#include <list>

/// Class for detecting and extracting JSON strings from byte stream.
/*!
  Class analyzes byte stream, tracks balance of curly braces { and }
  to extract complete JSON objects. Supports processing fragmented data
  and accumulating incomplete objects in temporary buffer.
*/
class CJsonReadStream
{
protected:
  static constexpr size_t kMaxQueuedStrings = 64; ///< Maximum queued complete frames
  enum class ECborState : uint8_t
  {
    None = 0,
    LenHi,
    LenLo,
    Payload
  };
  struct SFrame
  {
    std::string data;
    bool isCbor = false;
  };

  uint8_t *mBuf = nullptr; ///< Buffer for storing incomplete JSON objects between calls
  uint16_t mBufIndex = 0;  ///< Current index (size) of data in buffer
  uint16_t mSize;          ///< Maximum JSON object length (buffer holds mSize + 1 bytes with terminator)
  bool mFree;              ///< Automatic buffer memory deallocation flag
  bool mOverflow = false;  ///< Current JSON object does not fit into the buffer and will be dropped

  uint32_t mCount = 0;             ///< Counter of unmatched opening braces { (bracket balance)
  std::list<SFrame> mStrings;      ///< Queue of found and complete frames (JSON or CBOR)

  bool mResync;        ///< Restart on "{number}" found inside incomplete JSON object
  uint8_t mAbortByte;  ///< Optional out-of-band byte that aborts a partial frame
  bool mAllowCbor;     ///< Accept framed CBOR (0xFE + uint16_be len + payload) alongside JSON
  ECborState mCborState = ECborState::None;
  uint16_t mCborLen = 0;
  uint16_t mCborRemaining = 0;
  uint8_t mMark = 0;   ///< Size of possible "{number}" collected in mMarkBuf (0 - none)
  char mMarkBuf[7];    ///< Possible "{number}": brace, up to 5 digits, brace
#ifdef CONFIG_DATAFORMAT_JSON_STRING_AWARE
  bool mInString = false; ///< Quoted JSON string continues across chunks
  bool mEscape = false;   ///< Previous string byte was an unescaped backslash
#endif

  /// Append part of the current JSON object to the buffer.
  /*!
    If the object does not fit into the buffer, it is marked as overflowed: the rest of it
    is skipped and the whole object is dropped when its closing brace is found.
    \param[in] data Pointer to data
    \param[in] size Data size in bytes
  */
  void append(const uint8_t *data, int size);
  void pushFrame(std::string frame, bool isCbor = false);

public:
  static constexpr uint8_t kCborFrameMagic = 0xFE; ///< Prefix byte of a framed CBOR message (0xFE + uint16_be len + CBOR)

  /// Constructor for class.
  /*!
    \param[in] max_size Maximum JSON object length. Longer objects are dropped entirely.
    \param[in] auto_free Automatic buffer memory deallocation flag (default true)
    \param[in] resync Restart on "{number}" (up to 5 digits) found inside incomplete JSON object.
      For streams where every JSON object follows its checksum sent as "{number}": such a string
      is never a part of JSON object, so the sender has started a new frame and the incomplete
      object is dropped. The number itself is returned as a complete string.
    \param[in] abort_byte Optional out-of-band byte (0 disables). It drops incomplete data
      and is returned by get() as a one-byte notification in stream order.
    \param[in] allow_cbor Enable framed CBOR detection (0xFE + uint16_be len + CBOR) alongside JSON.
  */
  CJsonReadStream(uint16_t max_size, bool auto_free = true, bool resync = false, uint8_t abort_byte = 0, bool allow_cbor = false);
  CJsonReadStream(const CJsonReadStream &) = delete;
  CJsonReadStream &operator=(const CJsonReadStream &) = delete;
  CJsonReadStream(CJsonReadStream &&) = delete;
  CJsonReadStream &operator=(CJsonReadStream &&) = delete;

  /// Destructor for class.
  /*!
    Frees buffer memory and clears list of found JSON strings.
  */
  ~CJsonReadStream();

  /// Clear buffer and free memory.
  /*!
    Forcefully frees temporary buffer memory and resets class state.
  */
  void free();

  /// Add data for processing and JSON object search.
  /*!
    Analyzes byte stream, tracks balance of curly braces and extracts complete JSON objects.
    Incomplete objects are saved to temporary buffer for subsequent processing.
    An object longer than max_size is dropped entirely (never returned truncated).

    \param[in] data Pointer to byte array for analysis
    \param[in] size Data size in bytes
    \return true if there are incomplete JSON objects (awaiting more data), false if all objects are completed
  */
  bool add(uint8_t *data, uint16_t size);

  /// Get next complete frame or abort notification.
  /*!
    Removes the first queued JSON object, checksum marker or one-byte abort notification.

    \param[out] str Reference to string where found JSON string will be written
    \return true if string successfully obtained, false if queue is empty
  */
  bool get(std::string &str);

  /// Get next complete frame with its format flag (JSON or CBOR).
  /*!
    \param[out] str Frame bytes (JSON text or raw CBOR payload without 3-byte frame header)
    \param[out] isCbor true if frame was decoded from a framed CBOR message, false for JSON/control
    \return true if frame obtained, false if queue is empty
  */
  bool get(std::string &str, bool &isCbor);
};
