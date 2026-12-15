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

#ifndef DXFREADER_H
#define DXFREADER_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <istream>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "drw_textcodec.h"

//! Set of 64-bit handles. It replaces std::unordered_set, which allocates
//! one node per handle and scatters them in memory: a large drawing
//! registers millions of self handles while it is read. Drawings number
//! their objects upwards from 1, so handles below kBitmapLimit are kept in a
//! bitmap that is dense and accessed in order (at most 16 MiB); larger ones
//! go to a hash table with open addressing. Zero, the null handle, is not
//! stored.
class dxfHandleSet {
public:
    //! Adds value. Returns false if it was already present; true for zero.
    bool insert(std::uint64_t value);

private:
    static constexpr std::uint64_t kBitmapLimit = std::uint64_t{1} << 27;

    static std::size_t slotOf(std::uint64_t value, std::size_t mask) {
        // splitmix64 finalizer: handles are mostly consecutive numbers.
        value ^= value >> 30;
        value *= 0xbf58476d1ce4e5b9ULL;
        value ^= value >> 27;
        value *= 0x94d049bb133111ebULL;
        value ^= value >> 31;
        return static_cast<std::size_t>(value) & mask;
    }
    void grow();

    std::vector<std::uint64_t> m_bits;   // handles below kBitmapLimit
    std::vector<std::uint64_t> m_slots;  // hash table; zero marks an empty slot
    std::size_t m_size {0};
};

//! Size of an integer value of this group code in binary DXF, as the binary
//! readers read it: 1 byte for the boolean codes, 2, 4 or 8 bytes for the
//! 16-, 32- and 64-bit integer codes; 0 for codes that do not hold an
//! integer. The binary writer uses it, so it writes what the readers read.
std::size_t dxfBinaryIntegerBytes(int code);

//! Reads a stream in large blocks for the DXF readers, which take their
//! values from memory instead of making a stream call for each line or
//! value: that was several times slower. A failure (the stream ends before
//! a value is complete, or a read error) is sticky, like the stream's
//! failbit.
class dxfReadBuffer {
public:
    explicit dxfReadBuffer(std::istream *stream) : m_stream(stream) {}
    //! Ends the input at a Ctrl-Z, as the text mode of the C runtime on
    //! Windows does.
    void setStopAtCtrlZ(bool stop) { m_stopAtCtrlZ = stop; }
    //! Copies the next n bytes to dest. False if the input ends before.
    bool read(void *dest, std::size_t n);
    //! The bytes up to the next delimiter, which is consumed but not part
    //! of text; delimited tells whether it was found. Without one, text is
    //! the rest of the input. False if the input has no byte left. text is
    //! valid until the next call.
    bool readUntil(char delimiter, std::string_view &text, bool &delimited);
    bool failed() const { return m_failed; }
    //! Bytes of the input consumed so far.
    std::uint64_t consumed() const { return m_streamOffset - (m_end - m_pos); }

private:
    //! Reads the next block behind the unconsumed bytes. False on a read
    //! error or at the end of the input.
    bool fill();

    std::istream *m_stream;
    std::vector<char> m_buf;
    std::size_t m_pos {0};
    std::size_t m_end {0};
    std::uint64_t m_streamOffset {0};  // bytes taken from the stream
    bool m_stopAtCtrlZ {false};
    bool m_eof {false};
    bool m_failed {false};
};

class dxfReader {
public:
    enum TYPE {
        STRING,
        INT32,
        INT64,
        DOUBLE,
        BOOL,
        BINARY,
        INVALID
    };
    enum TYPE type;
public:
    dxfReader(std::istream *stream) : m_input(stream) {
        filestr = stream;
        type = INVALID;
    }
    virtual ~dxfReader() = default;
    bool readRec(int *code);
    //! Group code of the last record read, -1 before the first one.
    int lastCode() const { return m_lastCode; }
    //! Number of records read so far.
    std::uint64_t recordCount() const { return m_recordCount; }
    //! True if the last readRec() consumed its whole record, also when it
    //! then rejected the value (an invalid handle, for example): the stream
    //! is at the start of the next record. False if it stopped at the end of
    //! the stream or inside a record, where a binary stream cannot resync.
    bool atRecordBoundary() const { return m_atRecordBoundary; }

    std::string getString() {return strData;}
    const std::string& getRawValue() const { return rawData; }
    // Convert a validated hexadecimal handle string representable by the
    // legacy 32-bit object model. Typed records must use this form.
    std::uint32_t getHandleString();
    bool isValidHandleString() const;
    // Raw DXF carriers may retain a syntactically valid DWG-width handle
    // lexeme (one to sixteen hexadecimal digits) without narrowing it.
    bool isValidHandleLexeme() const;
    // Admit one code-5 self handle for this read session. References use
    // other group codes and are intentionally not registered here.
    bool registerSelfHandle();
    void setAllowWideHandleLexemes(bool allow) {
        m_allowWideHandleLexemes = allow;
    }
    bool allowsWideHandleLexemes() const {
        return m_allowWideHandleLexemes;
    }
    // DXF written by libdxfrw 0.5 holds the text style name in DIMSTYLE 340
    // and leaves 341 empty, where handles belong.
    void setAllowDimstyleNames(bool allow) {
        m_allowDimstyleNames = allow;
    }
    // Header variables, table records and BLOCK headers hold no entity
    // geometry. While this is on, readRec() skips a numeric value that does
    // not parse, such as NaN written as "nan.0" or "-1.#QNAN0" or a number
    // with a decimal comma, together with its group code, instead of failing.
    // Extended data numbers (codes 1010-1071) are always skipped that way.
    void setDropInvalidNumbers(bool drop) {
        m_dropInvalidNumbers = drop;
    }
    bool dropsInvalidNumbers() const {
        return m_dropInvalidNumbers;
    }
    //! Number of numeric values readRec() skipped as invalid.
    std::uint64_t droppedInvalidNumbers() const {
        return m_droppedInvalidNumbers;
    }
    std::string toUtf8String(std::string t) {return decoder.toUtf8(t);}
    std::string getUtf8String() {return decoder.toUtf8(strData);}
    double getDouble() {return doubleData;}
    int getInt32() {return intData;}
    std::int64_t getInt64() {return int64;}
    bool getBool() { return (intData==0) ? false : true;}
    int getVersion(){return decoder.getVersion();}
    void setVersion(const std::string &v, bool dxfFormat){decoder.setVersion(v, dxfFormat);}
    void setCodePage(const std::string &c){decoder.setCodePage(c, true);}
    void setDxfTextEncoding(DRW::DxfTextEncoding encoding) noexcept {
        decoder.setDxfTextEncoding(encoding);
    }
    std::string getCodePage(){ return decoder.getCodePage();}
    DRW::Version getSourceVersion() const { return decoder.getSourceVersion(); }
    bool hasSourceVersion() const { return decoder.hasSourceVersion(); }
    void setIgnoreComments(const bool bValue) {m_bIgnoreComments = bValue;}
    using ProgressCallback = std::function<bool(std::uint64_t done, std::uint64_t total)>;
    //! Calls *callback (not owned; may be null) every kProgressInterval
    //! records with the bytes consumed and total. When it returns false,
    //! this and every later readRec() fails.
    void setProgress(const ProgressCallback *callback, std::uint64_t total) {
        m_progress = callback;
        m_progressTotal = total;
    }

protected:
    //! One readRec() step; sets droppedValue when it skipped an invalid number.
    bool readRecord(int *codeData, bool &droppedValue);
    virtual bool readCode(int *code) = 0; //return true if successful (not EOF)
    virtual bool readString(std::string *text) = 0;
    virtual bool readString() = 0;
    virtual bool readBinary() = 0;
    virtual bool readInt16() = 0;
    virtual bool readInt32() = 0;
    virtual bool readInt64() = 0;
    virtual bool readDouble() = 0;
    virtual bool readBool() = 0;

protected:
    std::istream *filestr;
    dxfReadBuffer m_input;  // all reads from filestr go through it
    std::string strData;
    // Source value spelling for ASCII records; binary readers leave this as
    // the decoded representation and callers must use typed values instead.
    std::string rawData;
    double doubleData = 0.0;
    signed int intData = 0; //32 bits integer
    std::int64_t int64 = 0; // signed 64-bit integer (DXF codes 160-169)
    bool skip = false; //set to true for ascii dxf, false for binary
private:
    DRW_TextCodec decoder;
    bool m_bIgnoreComments {false};
    bool m_allowWideHandleLexemes {false};
    bool m_allowDimstyleNames {false};
    bool m_dropInvalidNumbers {false};
    std::uint64_t m_droppedInvalidNumbers {0};
    dxfHandleSet m_selfHandles;
    std::uint64_t m_currentSelfHandle {0};
    bool m_currentSelfHandleRegistered {false};
    int m_lastCode {-1};
    std::uint64_t m_recordCount {0};
    bool m_atRecordBoundary {true};
    static constexpr std::uint64_t kProgressInterval = 16384;
    const ProgressCallback *m_progress {nullptr};
    std::uint64_t m_progressTotal {0};
    bool m_cancelled {false};
};

class dxfReaderBinary : public dxfReader {
public:
    dxfReaderBinary(std::istream *stream):dxfReader(stream){skip = false; }
    virtual ~dxfReaderBinary() = default;
    virtual bool readCode(int *code);
    virtual bool readString(std::string *text);
    virtual bool readString();
    virtual bool readBinary();
    virtual bool readInt16();
    virtual bool readInt32();
    virtual bool readInt64();
    virtual bool readDouble();
    virtual bool readBool();
};

// Pre-R13 (R12/AC1009) binary DXF uses 1-byte group codes instead of the
// 2-byte little-endian codes of R13+. Only readCode differs; every value
// reader (string/double/int/...) is identical, so inherit them all.
class dxfReaderBinaryR12 : public dxfReaderBinary {
public:
    dxfReaderBinaryR12(std::istream *stream):dxfReaderBinary(stream){}
    virtual ~dxfReaderBinaryR12() = default;
    virtual bool readCode(int *code) override;
};

//! ASCII DXF reader. The lines it returns match std::getline: the text up
//! to the next '\n', or up to the end of the stream for a final line
//! without one.
//!
//! With crtTextMode the reader applies the input translation of the C
//! runtime's text mode on Windows to a stream opened in binary mode: CR LF
//! becomes LF, and a Ctrl-Z ends the input. Reading in binary mode avoids
//! the runtime's small buffered reads and its translation pass.
class dxfReaderAscii : public dxfReader {
public:
    explicit dxfReaderAscii(std::istream *stream, bool crtTextMode = false)
        : dxfReader(stream), m_crtTextMode(crtTextMode) {
        skip = true;
        m_input.setStopAtCtrlZ(crtTextMode);
    }
    virtual ~dxfReaderAscii() = default;
    virtual bool readCode(int *code);
    virtual bool readString(std::string *text);
    virtual bool readString();
    virtual bool readBinary();
    virtual bool readInt16();
    virtual bool readDouble();
    virtual bool readInt32();
    virtual bool readInt64();
    virtual bool readBool();

private:
    //! Next line without its '\n' and one trailing '\r'. The view is valid
    //! until the next call. Returns false, like std::getline sets failbit,
    //! when the stream ends before any character could be read.
    bool nextLine(std::string_view &line);
    //! Reads the next line into rawData for a numeric value.
    bool readNumberLine();

    bool m_crtTextMode {false};
};


/// Read one group code of a coordinate triplet - an origin plus an X and a Y
/// axis - into the three coordinates that carry it.  DXF spells this the same
/// way wherever a record stores such a frame: VPORT, VIEW and VIEWPORT use it
/// for their UCS, and MLEADER's context data for its content base point and
/// base direction/vertical.  The nine cases live here once instead of being
/// repeated per record.
///
/// Returns true when the code belonged to the triplet and was consumed.
inline bool readCoordTripletCode(int code, const std::unique_ptr<dxfReader>& reader,
                                 DRW_Coord& origin, DRW_Coord& xAxis,
                                 DRW_Coord& yAxis) {
    switch (code) {
    case 110: origin.x = reader->getDouble(); return true;
    case 120: origin.y = reader->getDouble(); return true;
    case 130: origin.z = reader->getDouble(); return true;
    case 111: xAxis.x = reader->getDouble(); return true;
    case 121: xAxis.y = reader->getDouble(); return true;
    case 131: xAxis.z = reader->getDouble(); return true;
    case 112: yAxis.x = reader->getDouble(); return true;
    case 122: yAxis.y = reader->getDouble(); return true;
    case 132: yAxis.z = reader->getDouble(); return true;
    default: return false;
    }
}

#endif // DXFREADER_H
