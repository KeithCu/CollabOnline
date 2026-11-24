/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4; fill-column: 100 -*- */
/*
 * Copyright the Collabora Office contributors.
 *
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "anyjson.hxx"

#include <com/sun/star/graphic/XGraphic.hpp>
#include <comphelper/base64.hxx>
#include <comphelper/sequence.hxx>
#include <cpo/uno/Sequence.hxx>
#include <o3tl/safeint.hxx>
#include <orcus/json_parser.hpp>
#include <rtl/character.hxx>
#include <rtl/textcvt.h>
#include <rtl/ustring.hxx>
#include <sal/log.hxx>
#include <tools/json_writer.hxx>
#include <tools/stream.hxx>
#include <vcl/dibtools.hxx>
#include <vcl/filter/PngImageReader.hxx>
#include <vcl/graph.hxx>
#include <vcl/graphicfilter.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace co::pythoncompute;

cpo::uno::Any co::pythoncompute::makeFormulaErrorAny(FormulaError e)
{
    // Prefer void for #N/A — SetResult maps TypeClass_VOID → NotAvailable.
    if (e == FormulaError::NotAvailable)
        return cpo::uno::Any();
    return cpo::uno::Any(CreateDoubleError(e));
}

namespace
{
/// The longest reason or traceback of a reply that is kept, in UTF-16 code units.
constexpr std::size_t kMaxDetailChars = 8 * 1024;

/** aText, or its first kMaxDetailChars code units without a split surrogate pair and an
    ellipsis after them when it is longer. */
OUString capDetail(std::u16string_view aText)
{
    if (aText.size() <= kMaxDetailChars)
        return OUString(aText);
    std::size_t nKeep = kMaxDetailChars;
    if (rtl::isHighSurrogate(aText[nKeep - 1]))
        --nKeep;
    return OUString::Concat(aText.substr(0, nKeep)) + u"\u2026";
}

void writeAnyValue(tools::JsonWriter& rWriter, const cpo::uno::Any& aValue,
                   std::optional<std::string_view> oName = std::nullopt);

template <typename Fn>
void withArray(tools::JsonWriter& rWriter, std::optional<std::string_view> oName, Fn fn)
{
    if (oName)
    {
        auto aArr = rWriter.startArray(*oName);
        fn();
    }
    else
    {
        auto aArr = rWriter.startAnonArray();
        fn();
    }
}

void writeNull(tools::JsonWriter& rWriter, std::optional<std::string_view> oName)
{
    if (oName)
    {
        std::string field = "\"";
        field += *oName;
        field += "\": null";
        rWriter.putRaw(field);
    }
    else
        rWriter.putRaw("null");
}

/** A numeric Any as double. Any's own >>= (double&) does not take the 64-bit integer
 *  types, so they are read as such and converted here. */
double numericAnyToDouble(const cpo::uno::Any& aValue)
{
    switch (aValue.getValueTypeClass())
    {
        case cpo::uno::TypeClass_HYPER:
        {
            sal_Int64 n = 0;
            aValue >>= n;
            return static_cast<double>(n);
        }
        case cpo::uno::TypeClass_UNSIGNED_HYPER:
        {
            sal_uInt64 n = 0;
            aValue >>= n;
            return static_cast<double>(n);
        }
        default:
        {
            double f = 0.0;
            aValue >>= f;
            return f;
        }
    }
}

void writeNumber(tools::JsonWriter& rWriter, std::optional<std::string_view> oName, double f)
{
    if (std::isnan(f) || std::isinf(f))
        writeNull(rWriter, oName);
    else if (oName)
        rWriter.put(*oName, f);
    else
        rWriter.putSimpleValue(f);
}

void writeSequenceElements(tools::JsonWriter& rWriter,
                           const cpo::uno::Sequence<cpo::uno::Any>& aSeq)
{
    for (sal_Int32 i = 0; i < aSeq.getLength(); ++i)
        writeAnyValue(rWriter, aSeq[i]);
}

void writeAnyGrid(tools::JsonWriter& rWriter,
                  const cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>>& aGrid,
                  std::optional<std::string_view> oName)
{
    withArray(rWriter, oName, [&]() {
        for (sal_Int32 r = 0; r < aGrid.getLength(); ++r)
        {
            auto aInner = rWriter.startAnonArray();
            writeSequenceElements(rWriter, aGrid[r]);
        }
    });
}

void writeDoubleGrid(tools::JsonWriter& rWriter,
                     const cpo::uno::Sequence<cpo::uno::Sequence<double>>& aGrid,
                     std::optional<std::string_view> oName)
{
    withArray(rWriter, oName, [&]() {
        for (sal_Int32 r = 0; r < aGrid.getLength(); ++r)
        {
            auto aInner = rWriter.startAnonArray();
            for (sal_Int32 c = 0; c < aGrid[r].getLength(); ++c)
                writeNumber(rWriter, std::nullopt, aGrid[r][c]);
        }
    });
}

void writeAnyValue(tools::JsonWriter& rWriter, const cpo::uno::Any& aValue,
                   std::optional<std::string_view> oName)
{
    if (!aValue.hasValue())
    {
        writeNull(rWriter, oName);
        return;
    }

    switch (aValue.getValueTypeClass())
    {
        case cpo::uno::TypeClass_BOOLEAN:
        {
            bool b = false;
            aValue >>= b;
            if (oName)
                rWriter.put(*oName, b);
            else
                rWriter.putRaw(b ? "true" : "false");
            return;
        }
        case cpo::uno::TypeClass_BYTE:
        case cpo::uno::TypeClass_SHORT:
        case cpo::uno::TypeClass_UNSIGNED_SHORT:
        case cpo::uno::TypeClass_LONG:
        case cpo::uno::TypeClass_UNSIGNED_LONG:
        case cpo::uno::TypeClass_HYPER:
        case cpo::uno::TypeClass_UNSIGNED_HYPER:
        case cpo::uno::TypeClass_FLOAT:
        case cpo::uno::TypeClass_DOUBLE:
            writeNumber(rWriter, oName, numericAnyToDouble(aValue));
            return;
        case cpo::uno::TypeClass_STRING:
        {
            OUString s;
            aValue >>= s;
            if (oName)
                rWriter.put(*oName, s);
            else
                rWriter.putSimpleValue(s);
            return;
        }
        case cpo::uno::TypeClass_SEQUENCE:
        {
            // Calc ranges arrive as Sequence<Sequence<Any>> — try grids first.
            // Sequence<Any> is a distinct UNO type and must not gate grids.
            cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
            if (aValue >>= aGrid)
            {
                writeAnyGrid(rWriter, aGrid, oName);
                return;
            }
            cpo::uno::Sequence<cpo::uno::Sequence<double>> aDGrid;
            if (aValue >>= aDGrid)
            {
                writeDoubleGrid(rWriter, aDGrid, oName);
                return;
            }
            cpo::uno::Sequence<cpo::uno::Any> aFlat;
            if (aValue >>= aFlat)
            {
                withArray(rWriter, oName, [&]() { writeSequenceElements(rWriter, aFlat); });
                return;
            }
            cpo::uno::Sequence<double> aDRow;
            if (aValue >>= aDRow)
            {
                withArray(rWriter, oName, [&]() {
                    for (sal_Int32 i = 0; i < aDRow.getLength(); ++i)
                        writeNumber(rWriter, std::nullopt, aDRow[i]);
                });
                return;
            }
            cpo::uno::Sequence<OUString> aSRow;
            if (aValue >>= aSRow)
            {
                withArray(rWriter, oName, [&]() {
                    for (sal_Int32 i = 0; i < aSRow.getLength(); ++i)
                        rWriter.putSimpleValue(aSRow[i]);
                });
                return;
            }
            break;
        }
        default:
            break;
    }
    SAL_INFO("scaddins.pythoncompute", "anyToJson: unsupported type -> null");
    writeNull(rWriter, oName);
}

// Convert aIn to a scalar, 2D grid (N×1 if flat), or "" for [] and zero-column rows.
// ReplyHandler maps null in result to "" and refuses a third list level, keeping rows scalar.
// Return nullopt on ragged or mixed scalar/row lists.
std::optional<cpo::uno::Any> toCellValue(const cpo::uno::Any& aIn)
{
    cpo::uno::Sequence<cpo::uno::Any> aList;
    if (!(aIn >>= aList))
        return aIn;
    if (!aList.hasElements())
        return cpo::uno::Any(OUString());
    if (aList[0].getValueTypeClass() != cpo::uno::TypeClass_SEQUENCE)
    {
        // A flat list is one N×1 column; a nested list after a scalar has no place in it.
        cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aColumn(aList.getLength());
        auto* pCells = aColumn.getArray();
        for (sal_Int32 i = 0; i < aList.getLength(); ++i)
        {
            if (aList[i].getValueTypeClass() == cpo::uno::TypeClass_SEQUENCE)
                return std::nullopt;
            pCells[i] = cpo::uno::Sequence<cpo::uno::Any>{ aList[i] };
        }
        return cpo::uno::Any(aColumn);
    }
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid(aList.getLength());
    auto* pRows = aGrid.getArray();
    for (sal_Int32 i = 0; i < aList.getLength(); ++i)
    {
        if (!(aList[i] >>= pRows[i]) || pRows[i].getLength() != pRows[0].getLength())
            return std::nullopt;
    }
    if (!pRows[0].hasElements())
        return cpo::uno::Any(OUString());
    return cpo::uno::Any(aGrid);
}

/** The first unpaired surrogate of s. */
std::optional<sal_Unicode> firstUnpairedSurrogate(std::u16string_view s)
{
    for (size_t i = 0; i < s.size(); ++i)
    {
        const sal_Unicode c = s[i];
        if (rtl::isHighSurrogate(c))
        {
            if (i + 1 >= s.size() || !rtl::isLowSurrogate(s[i + 1]))
                return c;
            ++i;
        }
        else if (rtl::isLowSurrogate(c))
            return c;
    }
    return std::nullopt;
}

/** The first unpaired surrogate of the text that writeAnyValue writes for a: its string, or one
 *  of the strings of its sequence. */
std::optional<sal_Unicode> firstUnpairedSurrogate(const cpo::uno::Any& a)
{
    OUString s;
    if (a >>= s)
        return firstUnpairedSurrogate(s);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
    if (a >>= aGrid)
    {
        for (const auto& rRow : aGrid)
        {
            for (const auto& rElem : rRow)
            {
                if (const std::optional<sal_Unicode> oUnit = firstUnpairedSurrogate(rElem))
                    return oUnit;
            }
        }
        return std::nullopt;
    }
    cpo::uno::Sequence<cpo::uno::Any> aSeq;
    if (a >>= aSeq)
    {
        for (const auto& rElem : aSeq)
        {
            if (const std::optional<sal_Unicode> oUnit = firstUnpairedSurrogate(rElem))
                return oUnit;
        }
        return std::nullopt;
    }
    cpo::uno::Sequence<OUString> aStrings;
    if (a >>= aStrings)
    {
        for (const auto& rString : aStrings)
        {
            if (const std::optional<sal_Unicode> oUnit = firstUnpairedSurrogate(rString))
                return oUnit;
        }
    }
    return std::nullopt;
}

// Max JSON nesting depth for a reply, counting its outer object. Deeper replies are rejected.
constexpr int kMaxJsonDepth = 64;

// Decode strict UTF-8 in s to rOut. Reject overlong, surrogate, and >U+10FFFF sequences.
bool decodeUtf8(std::string_view s, OUString& rOut)
{
    return rtl_convertStringToUString(&rOut.pData, s.data(), s.size(), RTL_TEXTENCODING_UTF8,
                                      RTL_TEXTTOUNICODE_FLAGS_UNDEFINED_ERROR
                                          | RTL_TEXTTOUNICODE_FLAGS_MBUNDEFINED_ERROR
                                          | RTL_TEXTTOUNICODE_FLAGS_INVALID_ERROR);
}

// Test whether s is valid strict UTF-8 without keeping the decoded string.
// Skip UTF-16 conversion for pure ASCII strings.
bool isStrictUtf8(std::string_view s)
{
    OUString aText;
    return std::none_of(s.begin(), s.end(),
                        [](char c) { return static_cast<unsigned char>(c) >= 0x80; })
           || decodeUtf8(s, aText);
}

// Top-level reply member currently being read.
enum class ReplyMember
{
    Other,
    Id,
    Status,
    Error,
    Traceback,
    Transient,
    SessionReset,
    Images,
    Result,
};

ReplyMember replyMemberOf(std::string_view sKey)
{
    if (sKey == "id")
        return ReplyMember::Id;
    if (sKey == "status")
        return ReplyMember::Status;
    if (sKey == "error")
        return ReplyMember::Error;
    if (sKey == "traceback")
        return ReplyMember::Traceback;
    if (sKey == "transient")
        return ReplyMember::Transient;
    if (sKey == "session_reset")
        return ReplyMember::SessionReset;
    if (sKey == "images")
        return ReplyMember::Images;
    if (sKey == "result")
        return ReplyMember::Result;
    return ReplyMember::Other;
}

// Parse a reply in one pass, keeping the first "images" entry's raw data_b64 bytes.
// Validate strict UTF-8, member types, depth, and no objects or 3D lists in result.
// Keep reading after violations to capture a later "id".
// Skip a traceback that is not a string, without marking the reply bad.
class ReplyHandler final : public orcus::json_handler
{
public:
    // Clear rId and fill it as soon as "id" is read.
    // This preserves it across a later parse error or exception.
    explicit ReplyHandler(OUString& rId)
        : mrId(rId)
    {
        mrId.clear();
    }

    void begin_object()
    {
        // Only the reply itself, objects inside images, unknown members and a traceback, which is
        // not kept then, may be objects.
        if (mnDepth > 0 && meMember != ReplyMember::Other && meMember != ReplyMember::Traceback
            && (meMember != ReplyMember::Images || mnDepth == 1))
            markBad();
        imageEntry();
        enter();
    }

    void end_object() { --mnDepth; }

    void begin_array()
    {
        if (mnDepth == 0)
            markBad(); // the reply is not an object
        else if (meMember == ReplyMember::Result)
        {
            // Reject a third list level. A result is at most a list of lists.
            if (maStack.size() == 2)
                markBad();
            else
                maStack.emplace_back();
        }
        else if (mnDepth == 1 && meMember == ReplyMember::Images)
        {
            // Reset image state when a repeated "images" key replaces an earlier one.
            mbHasImage = false;
            moImageData.reset();
        }
        else if (mnDepth == 1 && meMember != ReplyMember::Other
                 && meMember != ReplyMember::Traceback)
            markBad();
        imageEntry();
        enter();
    }

    void end_array()
    {
        --mnDepth;
        if (meMember != ReplyMember::Result)
            return;
        const cpo::uno::Any aArray(comphelper::containerToSequence(maStack.back()));
        maStack.pop_back();
        value(aArray);
    }

    void object_key(std::string_view sKey, bool)
    {
        if (!isStrictUtf8(sKey))
            markBad();
        if (mnDepth == 1)
        {
            meMember = replyMemberOf(sKey);
            // A repeated traceback member replaces the earlier one.
            if (meMember == ReplyMember::Traceback)
                maTraceback.clear();
        }
        mbImageDataNext = mbInFirstImage && mnDepth == 3 && meMember == ReplyMember::Images
                          && sKey == "data_b64";
        if (mbImageDataNext)
            moImageData.reset(); // last data_b64 wins, regardless of type
    }

    void string(std::string_view sValue, bool)
    {
        if (mbImageDataNext && mnDepth == 3)
        {
            if (isStrictUtf8(sValue))
                moImageData.emplace(sValue);
            else
                markBad();
            return;
        }
        // Check the UTF-8 of an unknown member's string, or of a string in images other than
        // data_b64, without keeping it. It still counts as a value.
        if (meMember == ReplyMember::Other || (meMember == ReplyMember::Images && mnDepth > 1))
        {
            if (isStrictUtf8(sValue))
                value(cpo::uno::Any());
            else
                markBad();
            return;
        }
        OUString aValue;
        if (decodeUtf8(sValue, aValue))
            value(cpo::uno::Any(aValue));
        else
            markBad();
    }

    void number(double fValue) { value(cpo::uno::Any(fValue)); }
    void boolean_true() { value(cpo::uno::Any(true)); }
    void boolean_false() { value(cpo::uno::Any(false)); }
    void null()
    {
        // Map null in result to an empty cell. For known members, void fails the type check.
        value(meMember == ReplyMember::Result ? cpo::uno::Any(OUString()) : cpo::uno::Any());
    }

    bool isBad() const { return mbBad; }
    const OUString& getStatus() const { return maStatus; }
    const OUString& getError() const { return maError; }
    /** The traceback member, or empty when it is missing or not a string. */
    const OUString& getTraceback() const { return maTraceback; }
    bool isTransient() const { return mbTransient; }
    bool isSessionReset() const { return mbSessionReset; }
    bool hasImage() const { return mbHasImage; }
    // Get the first images entry's data_b64 text, if it was a string.
    const std::optional<std::string>& getImageData() const { return moImageData; }
    const std::optional<cpo::uno::Any>& getResult() const { return moResult; }

private:
    void value(const cpo::uno::Any& aValue)
    {
        if (mnDepth == 0)
        {
            markBad(); // the reply is not an object
            return;
        }
        if (mnDepth > 1)
        {
            // Inside the result, mnDepth > 1 means inside one of its arrays (objects are bad).
            if (meMember == ReplyMember::Result)
                maStack.back().push_back(aValue);
            imageEntry();
            return;
        }
        switch (meMember)
        {
            case ReplyMember::Id:
                if (!(aValue >>= mrId))
                    markBad();
                break;
            case ReplyMember::Status:
                if (!(aValue >>= maStatus))
                    markBad();
                break;
            case ReplyMember::Error:
                if (!(aValue >>= maError))
                    markBad();
                break;
            case ReplyMember::Traceback:
                // Optional text: a traceback that is not a string is not kept.
                aValue >>= maTraceback;
                break;
            case ReplyMember::Transient:
                if (!(aValue >>= mbTransient))
                    markBad();
                break;
            case ReplyMember::SessionReset:
                if (!(aValue >>= mbSessionReset))
                    markBad();
                break;
            case ReplyMember::Images:
                markBad(); // a scalar where the array belongs
                break;
            case ReplyMember::Result:
                moResult = aValue;
                break;
            case ReplyMember::Other:
                break;
        }
    }

    void markBad()
    {
        mbBad = true;
        meMember = ReplyMember::Other; // ignore the rest of this member
        maStack.clear();
    }

    void enter()
    {
        if (++mnDepth > kMaxJsonDepth)
            markBad(); // orcus's own nesting limit still bounds its recursion
    }

    // Track the start of an images array entry before its value is read.
    void imageEntry()
    {
        if (mnDepth != 2 || meMember != ReplyMember::Images)
            return;
        mbInFirstImage = !mbHasImage;
        mbHasImage = true;
        mbImageDataNext = false;
    }

    OUString& mrId;
    OUString maStatus;
    OUString maError;
    OUString maTraceback;
    std::optional<cpo::uno::Any> moResult;
    std::optional<std::string> moImageData;
    std::vector<std::vector<cpo::uno::Any>> maStack; // the result's open arrays, innermost last
    int mnDepth = 0;
    ReplyMember meMember = ReplyMember::Other;
    bool mbTransient = false;
    bool mbSessionReset = false;
    bool mbHasImage = false;
    bool mbInFirstImage = false; // the images entry being read is the first one
    bool mbImageDataNext = false; // the next value is the first entry's data_b64
    bool mbBad = false;
};

// Limit the decoded pixels per image to 64 MiB of RGBA. A multi-scan JPEG adds up to
// 8 bytes a pixel of coefficients, bounded by vcl's 100-scan limit (LIMITSCANS,
// vcl/source/filter/jpeg/jpegc.cxx).
constexpr sal_Int64 kMaxImagePixels = sal_Int64(4096) * 4096;

// Cap base64 image text at 16 MiB, which decodes to at most 12 MiB.
// Longer text is skipped and reported as a transient error.
constexpr std::size_t kMaxImageBase64Bytes = 16 * 1024 * 1024;

// Cap total PNG chunks, including IHDR and IEND, regardless of their length.
// This fits 12 MiB of image data even in 1 KiB IDAT chunks.
constexpr sal_uInt32 kMaxPngChunks = 16384;

constexpr sal_uInt32 kPngPlteType = 0x504C5445; // "PLTE"
constexpr sal_uInt32 kPngTextType = 0x74455874; // "tEXt"

struct PngChunkLimit
{
    sal_uInt32 nType;
    sal_uInt32 nMaxCount;
    sal_uInt32 nMaxLength;
};

// Allowed PNG chunks between IHDR and IEND, each with a count and a byte limit.
// Every other type is refused, including zTXt, iTXt, iCCP, the APNG chunks, and msOG.
constexpr PngChunkLimit kPngChunkLimits[] = {
    { kPngPlteType, 1, 3 * 256 }, // PLTE: 256 colours of 3 bytes
    { PNG_TRNS_SIGNATURE, 1, 256 }, // tRNS: up to 256 alpha entries
    { PNG_PHYS_SIGNATURE, 1, 9 }, // pHYs: two 4-byte resolutions and unit byte
    { kPngTextType, 16, 4096 },
    // IDAT: kMaxPngChunks and kMaxImageBase64Bytes bound it. libpng inflates and drops data
    // after the last row. Only kMaxImageBase64Bytes bounds that, at about 1000 times the
    // PNG's bytes.
    { PNG_IDAT_SIGNATURE, kMaxPngChunks, SAL_MAX_UINT32 },
};

// Test whether s is non-empty standard padded base64: a length multiple of four,
// characters in [A-Za-z0-9+/], and at most two trailing '='. The unused bits before a pad
// are not checked.
bool isStrictBase64(std::string_view s)
{
    std::size_t nData = s.size();
    while (nData > 0 && s.size() - nData < 2 && s[nData - 1] == '=')
        --nData;
    return !s.empty() && s.size() % 4 == 0
           && s.find_first_not_of(
                  "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/")
                  >= nData;
}

// Test whether eFormat is an accepted raster format (PNG, JPEG, or BMP).
// Refuse SVG for embedded data: URIs, ICO for having no reader, and TIFF, GIF, and WebP
// because their headers do not bound decoder memory or CPU.
bool isAcceptedFormat(GraphicFileFormat eFormat)
{
    switch (eFormat)
    {
        case GraphicFileFormat::PNG:
        case GraphicFileFormat::JPG:
        case GraphicFileFormat::BMP:
            return true;
        default:
            return false;
    }
}

// Compute the pixel count of rSize, or nullopt if non-positive or overflowing sal_Int64.
std::optional<sal_Int64> framePixels(const Size& rSize)
{
    sal_Int64 nPixels = 0;
    if (rSize.Width() <= 0 || rSize.Height() <= 0
        || o3tl::checked_multiply<sal_Int64>(rSize.Width(), rSize.Height(), nPixels))
        return std::nullopt;
    return nPixels;
}

// Test whether PNG rBytes violates chunk framing or the allowlist. Require a 13-byte IHDR
// first, chunks within kPngChunkLimits and kMaxPngChunks, and a 0-byte terminal IEND.
// The signature is pre-checked and CRCs are left to libpng.
bool pngIsRefused(const cpo::uno::Sequence<sal_Int8>& rBytes)
{
    // Require 13-byte IHDR right after the signature to match GraphicDescriptor's size offset.
    constexpr sal_uInt64 kIhdrEnd
        = PNG_SIGNATURE_SIZE + PNG_SIZE_SIZE + PNG_TYPE_SIZE + PNG_IHDR_SIZE + PNG_CRC_SIZE;
    const sal_uInt8* pBytes = reinterpret_cast<const sal_uInt8*>(rBytes.getConstArray());
    const sal_uInt64 nSize = o3tl::make_unsigned(rBytes.getLength());
    const auto read32 = [pBytes](sal_uInt64 nAt) {
        return sal_uInt32(pBytes[nAt]) << 24 | sal_uInt32(pBytes[nAt + 1]) << 16
               | sal_uInt32(pBytes[nAt + 2]) << 8 | sal_uInt32(pBytes[nAt + 3]);
    };
    if (nSize < kIhdrEnd || read32(PNG_SIGNATURE_SIZE) != PNG_IHDR_SIZE
        || read32(PNG_SIGNATURE_SIZE + PNG_SIZE_SIZE) != PNG_IHDR_SIGNATURE)
        return true;
    std::array<sal_uInt32, std::size(kPngChunkLimits)> aCounts{};
    sal_uInt32 nChunks = 1; // IHDR
    // Walk each chunk: 4-byte length, 4-byte type, data, and 4-byte CRC.
    for (sal_uInt64 nAt = kIhdrEnd; nSize - nAt >= 12;)
    {
        const sal_uInt32 nLength = read32(nAt);
        const sal_uInt32 nType = read32(nAt + 4);
        if (++nChunks > kMaxPngChunks || nLength > nSize - nAt - 12)
            return true;
        nAt += 12 + sal_uInt64(nLength);
        if (nType == PNG_IEND_SIGNATURE)
            return nLength != 0 || nAt != nSize;
        const auto pLimit
            = std::find_if(std::begin(kPngChunkLimits), std::end(kPngChunkLimits),
                           [nType](const PngChunkLimit& r) { return r.nType == nType; });
        if (pLimit == std::end(kPngChunkLimits) || nLength > pLimit->nMaxLength
            || ++aCounts[pLimit - std::begin(kPngChunkLimits)] > pLimit->nMaxCount)
            return true;
    }
    return true; // missing IEND
}

// Map eFormat to GraphicFilter's import format index to restrict ImportGraphic to that format.
sal_uInt16 importFormatNumber(GraphicFileFormat eFormat)
{
    return GraphicFilter::GetGraphicFilter().GetImportFormatNumberForShortName(
        GraphicDescriptor::GetImportFormatShortName(eFormat));
}

// Decode base64 sBase64 into a still image within kMaxImagePixels. Return TransientError
// when sBase64 exceeds kMaxImageBase64Bytes or decode throws std::bad_alloc, and
// ImageRefused for any other failure, including a bitmap the backend cannot allocate.
std::variant<Graphic, ResultKind> importImage(std::string_view sBase64)
{
    if (sBase64.size() > kMaxImageBase64Bytes)
        return ResultKind::TransientError;
    if (!isStrictBase64(sBase64))
        return ResultKind::ImageRefused;
    try
    {
        cpo::uno::Sequence<sal_Int8> aBytes;
        comphelper::Base64::decode(aBytes, sBase64);
        const std::size_t nBytes = o3tl::make_unsigned(aBytes.getLength());
        // Reject GIF signatures before GraphicDescriptor::Detect(), which walks every GIF frame.
        // No accepted format starts with "GIF8".
        if (std::string_view(reinterpret_cast<const char*>(aBytes.getConstArray()), nBytes)
                .starts_with("GIF8"))
            return ResultKind::ImageRefused;
        SvMemoryStream aStream(aBytes.getArray(), nBytes, StreamMode::READ);
        // Detect format and dimensions on a separate stream to leave aStream positioned at 0.
        SvMemoryStream aHeader(aBytes.getArray(), nBytes, StreamMode::READ);
        GraphicDescriptor aDescriptor(aHeader, nullptr);
        const GraphicFileFormat eFormat
            = aDescriptor.Detect(true) ? aDescriptor.GetFileFormat() : GraphicFileFormat::NOT;
        if (!isAcceptedFormat(eFormat))
            return ResultKind::ImageRefused;
        Size aHeaderSize = aDescriptor.GetSizePixel();
        // Top-down BMPs store a negative signed height that GraphicDescriptor reads as unsigned.
        if (eFormat == GraphicFileFormat::BMP)
        {
            const sal_Int32 nSignedHeight
                = static_cast<sal_Int32>(static_cast<sal_uInt32>(aHeaderSize.Height()));
            if (nSignedHeight == SAL_MIN_INT32)
                return ResultKind::ImageRefused;
            if (nSignedHeight < 0)
                aHeaderSize.setHeight(-nSignedHeight);
        }
        // Refuse a header without a usable size.
        const std::optional<sal_Int64> oHeaderPixels = framePixels(aHeaderSize);
        if (!oHeaderPixels || *oHeaderPixels > kMaxImagePixels)
            return ResultKind::ImageRefused;
        if (eFormat == GraphicFileFormat::PNG && pngIsRefused(aBytes))
            return ResultKind::ImageRefused;
        Graphic aGraphic;
        if (eFormat == GraphicFileFormat::BMP)
        {
            // Decode only the checked DIB. The BMP filter also reads a trailing animation whose
            // frames declare their own sizes.
            Bitmap aBitmap;
            if (!ReadDIB(aBitmap, aStream, true) || aStream.GetError() != ERRCODE_NONE)
                return ResultKind::ImageRefused;
            aGraphic = Graphic(aBitmap);
        }
        else
        {
            const sal_uInt16 nFormat = importFormatNumber(eFormat);
            if (nFormat == GRFILTER_FORMAT_NOTFOUND
                || GraphicFilter::GetGraphicFilter().ImportGraphic(aGraphic, u"", aStream, nFormat)
                       != ERRCODE_NONE)
                return ResultKind::ImageRefused;
        }
        // Backstop check on decoded dimensions and animation. Pre-checks already bound the decoded
        // size and exclude animations (PNG allowlist, single-frame JPEG, DIB-only BMP), leaving no
        // known input caught only here.
        const std::optional<sal_Int64> oDecodedPixels = framePixels(aGraphic.GetSizePixel());
        if (aGraphic.IsAnimated() || !oDecodedPixels || *oDecodedPixels > kMaxImagePixels)
            return ResultKind::ImageRefused;
        // Return only the decoded bitmap to drop ImportGraphic's linked file bytes.
        // The bitmap preserves the preferred size and map mode.
        return Graphic(aGraphic.GetBitmap());
    }
    catch (const std::bad_alloc&)
    {
        SAL_WARN("scaddins.pythoncompute", "image import ran out of memory");
        return ResultKind::TransientError;
    }
    catch (...)
    {
        SAL_INFO("scaddins.pythoncompute", "image import threw");
        return ResultKind::ImageRefused;
    }
}
} // namespace

std::string co::pythoncompute::buildDataJson(const cpo::uno::Sequence<cpo::uno::Any>& aData)
{
    if (!aData.hasElements())
        return std::string();

    // JsonWriter emits objects only. Wrap as {"_": VALUE} and strip the wrapper.
    tools::JsonWriter aWriter;
    if (aData.getLength() == 1)
        writeAnyValue(aWriter, aData[0], "_");
    else
    {
        auto aArr = aWriter.startArray("_");
        writeSequenceElements(aWriter, aData);
    }
    std::string aDoc = aWriter.finishAndGetAsStdString();
    const std::string_view s(aDoc);
    const size_t nColon = s.find(':');
    if (nColon == std::string_view::npos || s.size() < 3)
        return "null";
    size_t nStart = nColon + 1;
    while (nStart < s.size() && s[nStart] == ' ')
        ++nStart;
    size_t nEnd = s.size();
    if (nEnd > 0 && s[nEnd - 1] == '}')
        --nEnd;
    while (nEnd > nStart && s[nEnd - 1] == ' ')
        --nEnd;
    aDoc.erase(nEnd);
    aDoc.erase(0, nStart);
    return aDoc;
}

std::optional<co::pythoncompute::UnpairedSurrogate>
co::pythoncompute::findUnpairedSurrogate(std::u16string_view sCode,
                                         std::u16string_view sInitScript,
                                         const cpo::uno::Sequence<cpo::uno::Any>& rData)
{
    if (const std::optional<sal_Unicode> oUnit = firstUnpairedSurrogate(sCode))
        return UnpairedSurrogate{ u"code", *oUnit };
    if (const std::optional<sal_Unicode> oUnit = firstUnpairedSurrogate(sInitScript))
        return UnpairedSurrogate{ u"PythonInitScript", *oUnit };
    for (const auto& rArg : rData)
    {
        if (const std::optional<sal_Unicode> oUnit = firstUnpairedSurrogate(rArg))
            return UnpairedSurrogate{ u"data", *oUnit };
    }
    return std::nullopt;
}

co::pythoncompute::ReplyResult
co::pythoncompute::jsonResultToAny(std::string_view jsonUtf8,
                                   const std::function<bool(const OUString&)>& rIsPending)
{
    ReplyResult aRes;
    try
    {
        ReplyHandler aReply(aRes.sId);
        bool bParsed = true;
        try
        {
            orcus::json_parser<ReplyHandler> aParser(jsonUtf8, aReply);
            aParser.parse();
        }
        catch (const orcus::parse_error&)
        {
            bParsed = false;
        }
        if (!bParsed || aReply.isBad())
        {
            aRes.sError = u"Python compute result JSON parse failed"_ustr;
            aRes.aValue = makeFormulaErrorAny(FormulaError::NoValue);
            aRes.eKind = ResultKind::ServiceError;
            return aRes;
        }

        // Skip conversion and image decoding when no pending request matches aRes.sId.
        if (rIsPending && !rIsPending(aRes.sId))
        {
            aRes.sError = u"Python compute reply is for no pending request"_ustr;
            aRes.aValue = makeFormulaErrorAny(FormulaError::NotAvailable);
            aRes.eKind = ResultKind::TransientError;
            return aRes;
        }

        // Propagate service-side session reset without failing the cell. The caller reruns
        // the document's =PY() cells in the new namespace.
        aRes.bSessionReset = aReply.isSessionReset();

        if (aReply.getStatus() == u"error")
        {
            if (!aReply.getError().isEmpty())
                aRes.sError = capDetail(aReply.getError());
            else
                aRes.sError = u"Python compute error"_ustr;
            // Optional: coolwsd's own errors carry none.
            aRes.sTraceback = capDetail(aReply.getTraceback());
            aRes.aValue = makeFormulaErrorAny(FormulaError::NoValue);
            // Retry errors the reply marks transient.
            // Errors from user code are not marked transient and stay final.
            aRes.eKind = aReply.isTransient() ? ResultKind::TransientError
                                              : ResultKind::ServiceError;
            return aRes;
        }

        // Decode the first image as the cell result, ignoring any result value.
        if (aReply.hasImage())
        {
            const std::variant<Graphic, ResultKind> aImport
                = aReply.getImageData() ? importImage(*aReply.getImageData())
                                        : ResultKind::ImageRefused;
            if (const auto* pKind = std::get_if<ResultKind>(&aImport))
            {
                aRes.sError = *pKind == ResultKind::TransientError
                                  ? u"Python compute response image is too large to decode"_ustr
                                  : u"Python compute response image cannot be shown"_ustr;
                aRes.aValue = makeFormulaErrorAny(FormulaError::NoValue);
                aRes.eKind = *pKind;
                return aRes;
            }
            aRes.aValue <<= std::get<Graphic>(aImport).GetXGraphic();
            aRes.eKind = ResultKind::Ok;
            return aRes;
        }

        if (!aReply.getResult())
        {
            aRes.sError = u"Python compute response missing result"_ustr;
            aRes.aValue = makeFormulaErrorAny(FormulaError::NoValue);
            aRes.eKind = ResultKind::ServiceError;
            return aRes;
        }

        const std::optional<cpo::uno::Any> oResult = toCellValue(*aReply.getResult());
        if (!oResult)
        {
            aRes.sError = u"Python compute result JSON parse failed"_ustr;
            aRes.aValue = makeFormulaErrorAny(FormulaError::NoValue);
            aRes.eKind = ResultKind::ServiceError;
            return aRes;
        }

        aRes.aValue = *oResult;
        aRes.eKind = ResultKind::Ok;
        return aRes;
    }
    catch (...)
    {
        // Keep any id already parsed to let the caller finish that pending request.
        aRes.sError = u"Python compute reply handling failed"_ustr;
        aRes.aValue = makeFormulaErrorAny(FormulaError::NotAvailable);
        aRes.eKind = ResultKind::TransientError;
        aRes.bSessionReset = false;
        return aRes;
    }
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
