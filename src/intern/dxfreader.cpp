/******************************************************************************
**  libDXFrw - Library to read/write DXF files (ascii & binary)              **
**                                                                           **
**  Copyright (C) 2011-2015 José F. Soriano, rallazz@gmail.com               **
**                                                                           **
**  This library is free software, licensed under the terms of the GNU       **
**  General Public License as published by the Free Software Foundation,     **
**  either version 2 of the License, or (at your option) any later version.  **
**  You should have received a copy of the GNU General Public License        **
**  along with this program.  If not, see <http://www.gnu.org/licenses/>.    **
******************************************************************************/

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <sstream>
#include <locale>
#include "dxfreader.h"
#include "fast_float.h"
#include "drw_textcodec.h"
#include "drw_dbg.h"
#include "drw_reserve.h"

namespace {

// Some writers right-align handles like numbers ("  3"): ignore the blanks
// around a handle, as AutoCAD and ezdxf do.
std::string_view trimDxfHandle(const std::string &text) {
    std::string_view view(text);
    while (!view.empty() && (view.front() == ' ' || view.front() == '\t'))
        view.remove_prefix(1);
    while (!view.empty() && (view.back() == ' ' || view.back() == '\t'))
        view.remove_suffix(1);
    return view;
}

bool parseDxfHandleLexeme(const std::string &text, std::uint64_t &value) {
    // A DWG handle is at most eight bytes. Preserve that width for raw DXF
    // replay; the typed readers use parseDxfHandle().
    const std::string_view handle = trimDxfHandle(text);
    if (handle.empty() || handle.size() > 16)
        return false;
    const char *begin = handle.data();
    const char *end = begin + handle.size();
    const auto result = std::from_chars(begin, end, value, 16);
    return result.ec == std::errc{} && result.ptr == end;
}

// The low 32 bits of a handle, as the DWG reader keys objects and references
// (dwgHandle::ref): some writers use all 64 bits (e.g. 1871802FCBBCFD0B).
bool parseDxfHandle(const std::string &text, std::uint32_t &value) {
    std::uint64_t wide = 0;
    if (!parseDxfHandleLexeme(text, wide))
        return false;
    value = static_cast<std::uint32_t>(wide);
    return true;
}

bool isDxfHexString(const std::string &text) {
    if ((text.size() & 1u) != 0u || text.size() / 2u > 127u)
        return false;
    for (char ch : text) {
        if (!std::isxdigit(static_cast<unsigned char>(ch)))
            return false;
    }
    return true;
}

bool isUnambiguousDxfHandleCode(int code) {
    return code == 105 || code == 1005 ||
           (code >= 320 && code <= 369) ||
           (code >= 390 && code <= 399) ||
           (code >= 480 && code <= 481);
}


// Group-code value types.
//
// This used to be a long if/else chain whose ranges overlapped by accident:
// codes 260-269 fell through to the boolean branch written for 290-299, and
// codes 482-998 fell through to the 1010-1059 double branch. Stating each
// range once makes the assignments, and the unassigned spans, visible.
//
// This table reproduces the previous dispatch exactly; it is a restatement,
// not a behaviour change. Order matters: the first matching row wins, so 1004
// (binary chunk) precedes the 999-1008 string range, and that range precedes
// the unassigned 482-998 span.
//
// Two things here are known to be unfinished, and both need a decision rather
// than a quiet edit:
//
//  * 482-998 is unassigned, so decoding it as a double is a guess. Because
//    every code in the span matches a row, the explicit unknown-code fallback
//    at the end of readRec() is unreachable for it.
//  * classifyDxfCode() in libdxfrw.cpp is a second copy of this map - its own
//    comment describes it as mirroring this dispatch - and the two have
//    already drifted: it classifies 260-269 as Int16 where this table says
//    boolean. The two agree today only because captureRawGroup() funnels
//    Int16, Int32 and Bool to the same getter. They are NOT interchangeable
//    elsewhere: the raw re-emit path writes a Bool through writeBool(), which
//    would turn a code-260 value other than 0 or 1 into a boolean, and
//    isValidRawDxfNumericString() validates Int16 against the int16 range but
//    Bool against the int32 range. Unifying the two maps therefore has to pick
//    a kind for 260-269 deliberately.
enum class DxfValueKind { Str, Dbl, I16, I32, I64, Bln, Bin, Unknown };

struct DxfCodeRange {
    int lo;
    int hi;
    DxfValueKind kind;
};

constexpr DxfCodeRange kDxfCodeRanges[] = {
    {   0,    9, DxfValueKind::Str},
    {  10,   59, DxfValueKind::Dbl},
    {  60,   79, DxfValueKind::I16},
    {  80,   89, DxfValueKind::Str},   // reserved
    {  90,   99, DxfValueKind::I32},
    { 100,  109, DxfValueKind::Str},   // subclass/control/embedded markers
    { 110,  149, DxfValueKind::Dbl},
    { 150,  159, DxfValueKind::Str},   // reserved
    { 160,  169, DxfValueKind::I64},
    { 170,  179, DxfValueKind::I16},
    { 180,  209, DxfValueKind::Str},   // reserved
    { 210,  259, DxfValueKind::Dbl},   // 3D point coordinates, incl. 240/242
    { 260,  269, DxfValueKind::Bln},   // not in the published table, but the
                                       // reader has always decoded these as a
                                       // boolean/integer and dxf_object_tests
                                       // pins code 260 as an INTEGER variant
    { 270,  289, DxfValueKind::I16},
    { 290,  299, DxfValueKind::Bln},
    { 300,  309, DxfValueKind::Str},
    { 310,  319, DxfValueKind::Bin},
    { 320,  369, DxfValueKind::Str},   // handles
    { 370,  389, DxfValueKind::I16},
    { 390,  399, DxfValueKind::Str},   // handles
    { 400,  409, DxfValueKind::I16},
    { 410,  419, DxfValueKind::Str},
    { 420,  429, DxfValueKind::I32},
    { 430,  439, DxfValueKind::Str},
    { 440,  449, DxfValueKind::I32},
    { 450,  459, DxfValueKind::I32},
    { 460,  469, DxfValueKind::Dbl},
    { 470,  481, DxfValueKind::Str},
    {1004, 1004, DxfValueKind::Bin},   // must precede the 999-1008 range
    { 999, 1008, DxfValueKind::Str},
    { 482,  998, DxfValueKind::Dbl},   // unassigned; see the note above
    {1009, 1059, DxfValueKind::Dbl},
    {1060, 1070, DxfValueKind::I16},
    {1071, 1071, DxfValueKind::I32},
};

// Every row above lies below this bound, so higher codes are Unknown.
constexpr int kDxfCodeTableSize = 1072;

// kDxfCodeRanges resolved per code once, so readRec does one lookup per
// record instead of scanning the rows.
const std::array<DxfValueKind, kDxfCodeTableSize> kDxfValueKinds = [] {
    std::array<DxfValueKind, kDxfCodeTableSize> kinds{};
    for (int code = 0; code < kDxfCodeTableSize; ++code) {
        kinds[code] = DxfValueKind::Unknown;
        for (const DxfCodeRange& range : kDxfCodeRanges) {
            if (code >= range.lo && code <= range.hi) {
                kinds[code] = range.kind;
                break;
            }
        }
    }
    return kinds;
}();

DxfValueKind dxfValueKindForCode(int code) {
    if (code < 0 || code >= kDxfCodeTableSize)
        return DxfValueKind::Unknown;
    return kDxfValueKinds[code];
}

// ASCII DXF number parsing. Each value has a fast path for the plain
// spellings that make up nearly every record, and the original strtoll /
// strtod path for everything else. The fast path accepts a value only when
// the original path accepts it with the same result in the "C" locale, and
// leaves every other spelling (a '+' sign, a hexadecimal float, an embedded
// NUL, an overflow, ...) to it, so the accepted values and the rejected
// lines stay the same. fast_float parses with the grammar and the correct
// rounding of std::from_chars, several times faster than strtod/strtol,
// which are locale-aware, set errno and were the main cost of a read.

// isspace() of the "C" locale: space, \t, \n, \v, \f and \r.
inline bool isCSpace(char ch) {
    return ch == ' ' || (ch >= '\t' && ch <= '\r');
}

bool parseIntegerFast(std::string_view text, long long &value) {
    const char *p = text.data();
    const char *end = p + text.size();
    while (p < end && isCSpace(*p))
        ++p;
    const auto result = fast_float::from_chars(p, end, value, 10);
    if (result.ec != std::errc{})
        return false;
    p = result.ptr;
    while (p < end && isCSpace(*p))
        ++p;
    return p == end;
}

// The original parse: leading and trailing whitespace allowed, nothing else.
bool parseIntegerSlow(const char *text, long long &value) {
    char *end = nullptr;
    errno = 0;
    const long long parsed = std::strtoll(text, &end, 10);
    while (end != nullptr && *end != '\0'
           && std::isspace(static_cast<unsigned char>(*end))) {
        ++end;
    }
    if (end == text || end == nullptr || *end != '\0' || errno == ERANGE)
        return false;
    value = parsed;
    return true;
}

bool parseInteger(std::string_view text, long long &value) {
    if (parseIntegerFast(text, value))
        return true;
    const std::string copy(text);
    return parseIntegerSlow(copy.c_str(), value);
}

// A group code line: up to four digits, right-aligned with spaces ("  0",
// " 10", "330", "1001"). Every other spelling goes to parseInteger.
bool parseGroupCodeFast(std::string_view text, long long &value) {
    const char *p = text.data();
    const char *end = p + text.size();
    while (p < end && *p == ' ')
        ++p;
    const char *digits = p;
    long long code = 0;
    while (p < end && p - digits < 4 && *p >= '0' && *p <= '9') {
        code = code * 10 + (*p - '0');
        ++p;
    }
    if (p == digits)
        return false;
    while (p < end && isCSpace(*p))
        ++p;
    if (p != end)
        return false;
    value = code;
    return true;
}

bool parseDoubleFast(std::string_view text, double &value) {
    const char *p = text.data();
    const char *end = p + text.size();
    while (p < end && isCSpace(*p))
        ++p;
    // Out of range (an overflow, or an underflow to zero or a subnormal) is
    // left to strtod, which accepts the underflow.
    const auto result = fast_float::from_chars(p, end, value);
    if (result.ec != std::errc{} || !std::isfinite(value))
        return false;
    p = result.ptr;
    while (p < end && isCSpace(*p))
        ++p;
    return p == end;
}

// The original parse. Overflow gives infinity. Underflow also sets ERANGE
// but is a valid, tiny value: libdxfrw 0.5 wrote 4.94065645841e-324 for
// $PSVPSCALE.
bool parseDoubleSlow(const char *text, double &value) {
    char *end = nullptr;
    errno = 0;
    const double parsed = std::strtod(text, &end);
    while (end != nullptr && *end != '\0'
           && std::isspace(static_cast<unsigned char>(*end))) {
        ++end;
    }
    if (end == text || end == nullptr || *end != '\0'
        || !std::isfinite(parsed)) {
        return false;
    }
    value = parsed;
    return true;
}

bool parseDouble(std::string_view text, double &value) {
    if (parseDoubleFast(text, value))
        return true;
    const std::string copy(text);
    return parseDoubleSlow(copy.c_str(), value);
}

// Read size of dxfReadBuffer; a longer line grows the buffer.
constexpr std::size_t kReadBlockSize = 512u * 1024u;

}  // namespace

std::size_t dxfBinaryIntegerBytes(int code) {
    switch (dxfValueKindForCode(code)) {
    case DxfValueKind::Bln: return 1;
    case DxfValueKind::I16: return 2;
    case DxfValueKind::I32: return 4;
    case DxfValueKind::I64: return 8;
    default: return 0;
    }
}

bool dxfHandleSet::insert(std::uint64_t value) {
    if (value == 0)
        return true;  // the empty-slot marker; never stored
    if (value < kBitmapLimit) {
        const std::size_t word = static_cast<std::size_t>(value >> 6);
        if (word >= m_bits.size()) {
            constexpr std::size_t maxWords = static_cast<std::size_t>(kBitmapLimit >> 6);
            m_bits.resize(std::max(word + 1, std::min(m_bits.size() * 2, maxWords)), 0);
        }
        const std::uint64_t bit = std::uint64_t{1} << (value & 63u);
        if ((m_bits[word] & bit) != 0)
            return false;
        m_bits[word] |= bit;
        return true;
    }
    if ((m_size + 1) * 2 > m_slots.size())
        grow();
    const std::size_t mask = m_slots.size() - 1;
    for (std::size_t i = slotOf(value, mask);; i = (i + 1) & mask) {
        if (m_slots[i] == value)
            return false;
        if (m_slots[i] == 0) {
            m_slots[i] = value;
            ++m_size;
            return true;
        }
    }
}

void dxfHandleSet::grow() {
    std::vector<std::uint64_t> slots(m_slots.empty() ? 1024 : m_slots.size() * 2, 0);
    slots.swap(m_slots);
    const std::size_t mask = m_slots.size() - 1;
    for (std::uint64_t value : slots) {
        if (value == 0)
            continue;
        std::size_t i = slotOf(value, mask);
        while (m_slots[i] != 0)
            i = (i + 1) & mask;
        m_slots[i] = value;
    }
}

bool dxfReader::readRec(int *codeData) {
    // Repeats only after skipping an invalid number (see setDropInvalidNumbers).
    bool droppedValue = false;
    do {
        droppedValue = false;
        if (readRecord(codeData, droppedValue))
            return true;
    } while (droppedValue);
    return false;
}

bool dxfReader::readRecord(int *codeData, bool &droppedValue) {
//    std::string text;
    int code;

    if (codeData == nullptr || filestr == nullptr)
        return false;

    auto invalidateRecord = [this]() {
        type = INVALID;
        strData.clear();
        rawData.clear();
        doubleData = 0.0;
        intData = 0;
        int64 = 0;
        m_currentSelfHandle = 0;
        m_currentSelfHandleRegistered = false;
    };
    invalidateRecord();

    if (m_cancelled)
        return false;
    if (m_progress != nullptr && *m_progress && m_recordCount % kProgressInterval == 0
        && !(*m_progress)(m_input.consumed(), m_progressTotal)) {
        m_cancelled = true;
        return false;
    }

    m_atRecordBoundary = false;
    // Comments are ignored only after the first SECTION marker. Skip a run
    // iteratively so hostile input cannot grow the call stack.
    do {
        if (!readCode(&code))
            return false;
        if (code != 999 || !m_bIgnoreComments)
            break;
        if (!readString()) {
            invalidateRecord();
            return false;
        }
    } while (true);

    *codeData = code;
    m_lastCode = code;
    ++m_recordCount;

    bool valueOk = true;
    bool numeric = true;
    switch (dxfValueKindForCode(code)) {
    case DxfValueKind::Str:    valueOk = readString(); numeric = false; break;
    case DxfValueKind::Dbl:    valueOk = readDouble(); break;
    case DxfValueKind::I16:    valueOk = readInt16();  break;
    case DxfValueKind::I32:    valueOk = readInt32();  break;
    case DxfValueKind::I64:    valueOk = readInt64();  break;
    case DxfValueKind::Bln:    valueOk = readBool();   break;
    case DxfValueKind::Bin:    valueOk = readBinary(); numeric = false; break;
    case DxfValueKind::Unknown:
        if (skip) {
            //skip safely this dxf entry ( ok for ascii dxf)
            valueOk = readString();
            numeric = false;
            break;
        }
        //break in binary files because the conduct is unpredictable
        invalidateRecord();
        return false;
    }

    // The value was read to its end but is no number: go on with the next
    // record where that is allowed.
    if (!valueOk && numeric && !m_input.failed()
        && (m_dropInvalidNumbers || (code >= 1010 && code <= 1071))) {
        DRW_DBG("dxfReader::readRec: skipping invalid number, code ");
        DRW_DBG(code); DRW_DBG("\n");
        ++m_droppedInvalidNumbers;
        invalidateRecord();
        droppedValue = true;
        return false;
    }

    // A final record without a trailing newline is complete; only running out
    // of input inside a value fails (the buffer's failure, like failbit).
    if (!valueOk || m_input.failed()) {
        invalidateRecord();
        return false;
    }
    m_atRecordBoundary = true;
    // Code 5 is intentionally excluded: DIMSTYLE uses it for a block-name
    // string in valid files. All other pointer/handle ranges are unambiguous.
    if (isUnambiguousDxfHandleCode(code)) {
        // Any well-formed handle of up to 64 bits: the readers get its low 32
        // bits from getHandleString() (see parseDxfHandle).
        const bool validHandle = isValidHandleLexeme();
        const bool dimstyleName = m_allowDimstyleNames
            && (code == 340 || (code > 340 && code <= 344 && strData.empty()));
        if (!validHandle && !dimstyleName) {
            invalidateRecord();
            return false;
        }
    }
    return true;
}
std::uint32_t dxfReader::getHandleString(){
    std::uint32_t value = 0;
    if (!parseDxfHandle(strData, value))
        return 0;
    return value;
}

bool dxfReader::isValidHandleString() const {
    std::uint32_t value = 0;
    return parseDxfHandle(strData, value);
}

bool dxfReader::isValidHandleLexeme() const {
    std::uint64_t value = 0;
    return parseDxfHandleLexeme(strData, value);
}

bool dxfReader::registerSelfHandle() {
    std::uint64_t value = 0;
    if (!parseDxfHandleLexeme(strData, value))
        return false;
    // Zero is the null handle, not a drawing object identity.
    if (value == 0)
        return true;
    // Raw proxy entities admit code 5 once through their proxy host and once
    // through the lossless carrier. Treat those two admissions of the same
    // record as one registration, while still rejecting a later record.
    if (m_currentSelfHandleRegistered && m_currentSelfHandle == value)
        return true;
    if (!m_selfHandles.insert(value))
        return false;
    m_currentSelfHandle = value;
    m_currentSelfHandleRegistered = true;
    return true;
}

bool dxfReadBuffer::fill() {
    // Keep the unconsumed bytes and read the next block behind them.
    if (m_pos > 0) {
        std::memmove(m_buf.data(), m_buf.data() + m_pos, m_end - m_pos);
        m_end -= m_pos;
        m_pos = 0;
    }
    if (m_buf.empty())
        m_buf.resize(kReadBlockSize);
    else if (m_end == m_buf.size())
        m_buf.resize(m_buf.size() * 2);  // a line longer than the buffer
    m_stream->read(m_buf.data() + m_end,
                   static_cast<std::streamsize>(m_buf.size() - m_end));
    if (m_stream->bad())
        return false;
    std::size_t readEnd = m_end + static_cast<std::size_t>(m_stream->gcount());
    if (!m_stream->good())
        m_eof = true;
    if (m_stopAtCtrlZ) {
        const void *ctrlZ = std::memchr(m_buf.data() + m_end, '\x1A', readEnd - m_end);
        if (ctrlZ != nullptr) {
            readEnd = static_cast<std::size_t>(static_cast<const char *>(ctrlZ) - m_buf.data());
            m_eof = true;
        }
    }
    m_streamOffset += readEnd - m_end;
    m_end = readEnd;
    return true;
}

bool dxfReadBuffer::read(void *dest, std::size_t n) {
    if (m_failed)
        return false;
    while (m_end - m_pos < n) {
        if (m_eof || !fill()) {
            m_failed = true;
            return false;
        }
    }
    std::memcpy(dest, m_buf.data() + m_pos, n);
    m_pos += n;
    return true;
}

bool dxfReadBuffer::readUntil(char delimiter, std::string_view &text, bool &delimited) {
    if (m_failed)
        return false;
    std::size_t searched = 0;  // bytes after m_pos known not to hold it
    for (;;) {
        const char *begin = m_buf.data() + m_pos;
        if (m_pos + searched < m_end) {
            const void *found = std::memchr(begin + searched, delimiter, m_end - m_pos - searched);
            if (found != nullptr) {
                const char *textEnd = static_cast<const char *>(found);
                text = std::string_view(begin, static_cast<std::size_t>(textEnd - begin));
                m_pos = static_cast<std::size_t>(textEnd - m_buf.data()) + 1;
                delimited = true;
                return true;
            }
            searched = m_end - m_pos;
        }
        if (m_eof) {
            if (m_pos == m_end) {
                m_failed = true;
                return false;
            }
            text = std::string_view(begin, m_end - m_pos);
            m_pos = m_end;
            delimited = false;
            return true;
        }
        if (!fill()) {
            m_failed = true;
            return false;
        }
    }
}

bool dxfReaderBinary::readCode(int *code) {
    unsigned char buffer[2] = {};
    if (!m_input.read(buffer, 2))
        return false;
    *code = static_cast<int>(buffer[0])
        | (static_cast<int>(buffer[1]) << 8);
    DRW_DBG(*code); DRW_DBG("\n");

    return true;
}

bool dxfReaderBinaryR12::readCode(int *code) {
    unsigned char b = 0;
    if (!m_input.read(&b, 1))
        return false;
    if (b == 255) {
        // 0xFF is the extended-data escape: the real 16-bit LE group code
        // follows in the next two bytes (R12 carries xdata codes >= 255 this
        // way). Matches ezdxf binary_tags_loader.
        unsigned char buffer[2] = {};
        if (!m_input.read(buffer, 2))
            return false;
        *code = static_cast<int>(buffer[0])
            | (static_cast<int>(buffer[1]) << 8);
    } else {
        *code = static_cast<int>(b);
    }
    DRW_DBG(*code); DRW_DBG("\n");

    return true;
}

// A string runs up to its terminating NUL; one that the input ends before is
// invalid.
bool dxfReaderBinary::readString() {
    type = STRING;
    std::string_view text;
    bool terminated = false;
    if (!m_input.readUntil('\0', text, terminated)) {
        strData.clear();
        rawData.clear();
        return false;
    }
    strData.assign(text.data(), text.size());
    rawData = strData;
    DRW_DBG(strData); DRW_DBG("\n");
    return terminated;
}

bool dxfReaderBinary::readString(std::string *text) {
    type = STRING;
    std::string_view value;
    bool terminated = false;
    if (!m_input.readUntil('\0', value, terminated)) {
        text->clear();
        rawData.clear();
        return false;
    }
    text->assign(value.data(), value.size());
    rawData = *text;
    DRW_DBG(*text); DRW_DBG("\n");
    return terminated;
}

bool dxfReaderBinary::readBinary() {
    type = BINARY;
    unsigned char chunklen {0};
    if (!m_input.read(&chunklen, 1))
        return false;
    // Binary DXF stores binary chunks as a one-byte length, but the DXF
    // format limits each 310-319/1004 chunk to 127 bytes.
    if (chunklen > 127)
        return false;
    // Capture the chunk bytes as an upper-hex string — the canonical ASCII form
    // of binary codes (310-319/1004) — so getString() returns the real data.
    unsigned char bytes[127] = {};
    if (!m_input.read(bytes, chunklen))
        return false;
    strData.clear();
    if (!DRW::reserve(strData, static_cast<int>(chunklen) * 2))
        return false;
    static const char hex[] = "0123456789ABCDEF";
    for (unsigned i = 0; i < chunklen; ++i) {
        strData.push_back(hex[(bytes[i] >> 4) & 0xF]);
        strData.push_back(hex[bytes[i] & 0xF]);
    }
    rawData = strData;
    DRW_DBG( chunklen); DRW_DBG( " byte(s) binary data read\n");

    return true;
}

bool dxfReaderBinary::readInt16() {
    type = INT32;
    unsigned char buffer[2] = {};
    if (!m_input.read(buffer, 2))
        return false;
    intData = static_cast<std::int16_t>((static_cast<unsigned char>(buffer[1]) << 8)
                                  | static_cast<unsigned char>(buffer[0]));
    DRW_DBG(intData); DRW_DBG("\n");
    return true;
}

bool dxfReaderBinary::readInt32() {
    type = INT32;
    unsigned char buffer[4] = {};
    if (!m_input.read(buffer, 4))
        return false;
    std::uint32_t value = static_cast<std::uint32_t>(buffer[0])
        | (static_cast<std::uint32_t>(buffer[1]) << 8)
        | (static_cast<std::uint32_t>(buffer[2]) << 16)
        | (static_cast<std::uint32_t>(buffer[3]) << 24);
    intData = static_cast<std::int32_t>(value);
    DRW_DBG(intData); DRW_DBG("\n");
    return true;
}

bool dxfReaderBinary::readInt64() {
    type = INT64;
    unsigned char buffer[8] = {};
    if (!m_input.read(buffer, 8))
        return false;
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(buffer[i]) << (8 * i);
    std::memcpy(&int64, &value, sizeof(int64));
    DRW_DBG(int64); DRW_DBG(" int64\n");
    return true;
}

bool dxfReaderBinary::readDouble() {
    type = DOUBLE;
    unsigned char buffer[8] = {};
    if (!m_input.read(buffer, 8))
        return false;
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(buffer[i]) << (8 * i);
    std::memcpy(&doubleData, &value, sizeof(doubleData));
    DRW_DBG(doubleData); DRW_DBG("\n");
    return std::isfinite(doubleData);
}

//saved as int or add a bool member??
bool dxfReaderBinary::readBool() {
    type = BOOL;
    unsigned char buffer[1] = {};
    if (!m_input.read(buffer, 1))
        return false;
    intData = static_cast<int>(buffer[0]);
    DRW_DBG(intData); DRW_DBG("\n");
    return true;
}

bool dxfReaderAscii::nextLine(std::string_view &line) {
    bool terminated = false;
    if (!m_input.readUntil('\n', line, terminated))
        return false;
    // Text mode reads CR LF as LF.
    if (terminated && m_crtTextMode && !line.empty() && line.back() == '\r')
        line.remove_suffix(1);
    if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);
    return true;
}

bool dxfReaderAscii::readNumberLine() {
    type = STRING;
    std::string_view line;
    if (!nextLine(line)) {
        rawData.clear();
        return false;
    }
    rawData.assign(line.data(), line.size());
    return true;
}

bool dxfReaderAscii::readCode(int *code) {
    std::string_view line;
    if (!nextLine(line))
        return false;
    long long parsed = 0;
    if (!(parseGroupCodeFast(line, parsed) || parseInteger(line, parsed))
        || parsed < 0 || parsed > 1071)
        return false;
    *code = static_cast<int>(parsed);
    DRW_DBG(*code); DRW_DBG("\n");
    return true;
}

bool dxfReaderAscii::readString(std::string *text) {
    type = STRING;
    std::string_view line;
    if (!nextLine(line)) {
        text->clear();
        rawData.clear();
        return false;
    }
    text->assign(line.data(), line.size());
    rawData = *text;
    return true;
}

bool dxfReaderAscii::readString() {
    type = STRING;
    std::string_view line;
    if (!nextLine(line)) {
        strData.clear();
        rawData.clear();
        return false;
    }
    strData.assign(line.data(), line.size());
    rawData = strData;
    DRW_DBG(strData); DRW_DBG("\n");
    return true;
}

bool dxfReaderAscii::readBinary() {
    if (!readString())
        return false;
    // ASCII DXF binary groups are complete hexadecimal byte pairs. Rejecting
    // malformed data here keeps typed and raw record paths transactional.
    if (!isDxfHexString(strData))
        return false;
    type = BINARY;
    return true;
}

bool dxfReaderAscii::readInt16() {
    if (!readNumberLine())
        return false;
    long long parsed = 0;
    // DXF 16-bit flag fields may be written as an unsigned bit pattern (for
    // example 0x8001). Keep both signed values and all values representable
    // by the two-byte field.
    if (!parseInteger(rawData, parsed)
        || parsed < std::numeric_limits<std::int16_t>::min()
        || parsed > std::numeric_limits<std::uint16_t>::max()) {
        return false;
    }
    type = INT32;
    intData = static_cast<int>(parsed);
    DRW_DBG(intData); DRW_DBG("\n");
    return true;
}

bool dxfReaderAscii::readInt32() {
    if (!readNumberLine())
        return false;
    long long parsed = 0;
    if (!parseInteger(rawData, parsed)
        || parsed < std::numeric_limits<std::int32_t>::min()
        || parsed > std::numeric_limits<std::int32_t>::max()) {
        return false;
    }
    type = INT32;
    intData = static_cast<int>(parsed);
    DRW_DBG(intData); DRW_DBG("\n");
    return true;
}

bool dxfReaderAscii::readInt64() {
    if (!readNumberLine())
        return false;
    long long parsed = 0;
    if (!parseInteger(rawData, parsed))
        return false;
    type = INT64;
    int64 = static_cast<std::int64_t>(parsed);
    DRW_DBG(int64); DRW_DBG(" int64\n");
    return true;
}

bool dxfReaderAscii::readDouble() {
    if (!readNumberLine())
        return false;
    double parsed = 0.0;
    if (!parseDouble(rawData, parsed)) {
        DRW_DBG("dxfReaderAscii::readDouble(): reading double error: ");
        DRW_DBG(rawData);
        DRW_DBG('\n');
        return false;
    }
    type = DOUBLE;
    doubleData = parsed;
    DRW_DBG(doubleData); DRW_DBG('\n');
    return true;
}

//saved as int or add a bool member??
bool dxfReaderAscii::readBool() {
    if (!readNumberLine())
        return false;
    long long parsed = 0;
    if (!parseInteger(rawData, parsed)
        || parsed < std::numeric_limits<std::int32_t>::min()
        || parsed > std::numeric_limits<std::int32_t>::max()) {
        return false;
    }
    type = BOOL;
    intData = static_cast<int>(parsed);
    DRW_DBG(intData); DRW_DBG("\n");
    return true;
}
