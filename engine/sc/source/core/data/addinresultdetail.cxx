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

#include <addinresultdetail.hxx>

#include <attrib.hxx>
#include <document.hxx>
#include <formulacell.hxx>
#include <scitems.hxx>

#include <o3tl/string_view.hxx>
#include <rtl/character.hxx>
#include <rtl/ustrbuf.hxx>

#include <cassert>
#include <utility>

namespace
{
// Max UTF-16 code units shown for the first line of an error reason.
constexpr std::size_t kMaxErrorLineChars = 512;

// Test whether c is displayable: not a C0/C1 control, DEL, or Unicode Bidi_Control character.
bool isShownErrorChar(sal_Unicode c)
{
    return c >= ' ' && (c < 0x7f || c > 0x9f) && c != 0x061c && c != 0x200e && c != 0x200f
           && (c < 0x202a || c > 0x202e) && (c < 0x2066 || c > 0x2069);
}

// Test whether sheet protection hides the formula or cell at rPos.
// Reason, details, and output can reveal the formula or code.
bool isFormulaHidden(const ScDocument& rDoc, const ScAddress& rPos)
{
    if (!rDoc.IsTabProtected(rPos.Tab()))
        return false;
    const ScProtectionAttr& rProtection = rDoc.GetAttr(rPos, ATTR_PROTECTION);
    return rProtection.GetHideFormula() || rProtection.GetHideCell();
}

// Truncate aText to nMax UTF-16 code units plus an ellipsis, without splitting a surrogate pair.
OUString cutText(std::u16string_view aText, std::size_t nMax)
{
    if (aText.size() <= nMax)
        return OUString(aText);
    std::size_t nLength = nMax;
    if (rtl::isHighSurrogate(aText[nLength - 1]))
        --nLength;
    return OUString::Concat(aText.substr(0, nLength)) + u"\u2026";
}

// Extract the first line of aText (up to CR/LF or line/paragraph separator), strip disallowed
// control and bidi characters, trim, and cap at kMaxErrorLineChars.
OUString firstShownLine(std::u16string_view aText)
{
    aText = aText.substr(0, aText.find_first_of(u"\n\r\u2028\u2029"));
    OUStringBuffer aBuffer;
    for (const sal_Unicode c : aText)
    {
        if (isShownErrorChar(c))
            aBuffer.append(c);
    }
    return cutText(o3tl::trim(std::u16string_view(aBuffer)), kMaxErrorLineChars);
}

// Strip control and bidi characters from aText, keeping line feed and tab.
OUString shownLines(std::u16string_view aText)
{
    OUStringBuffer aBuffer;
    for (const sal_Unicode c : aText)
    {
        if (c == '\n' || c == '\t' || isShownErrorChar(c))
            aBuffer.append(c);
    }
    return aBuffer.makeStringAndClear();
}

// Look up the stored add-in result detail for rCell, or return nullptr if none.
const ScAddInResultDetail* findAddInResultDetail(const ScDocument& rDoc, const ScFormulaCell& rCell)
{
    if (!rCell.HasAddInResultDetail())
        return nullptr;
    const auto& rDetails = rDoc.GetAddInResultDetails();
    const auto it = rDetails.find(&rCell);
    return it == rDetails.end() ? nullptr : &it->second;
}
} // namespace

// Stored in memory only. Recalculation repopulates details from the volatile result.
bool ScDocument::SetAddInResultDetail(ScFormulaCell& rCell, ScAddInResultDetail aDetail)
{
    assert(&rCell.GetDocument() == this);
    assert(!IsThreadedGroupCalcInProgress());
    const bool bReason = !aDetail.aReason.isEmpty() && aDetail.nError != FormulaError::NONE;
    if (!bReason && aDetail.aOutput.isEmpty())
        return ClearAddInResultDetail(rCell);
    if (!bReason)
    {
        aDetail.aReason.clear();
        aDetail.aDetails.clear();
        aDetail.nError = FormulaError::NONE;
    }
    if (rCell.HasAddInResultDetail())
    {
        if (const auto it = maAddInResultDetails.find(&rCell); it != maAddInResultDetails.end())
        {
            if (it->second == aDetail)
                return false;
            it->second = std::move(aDetail);
            return true;
        }
    }
    maAddInResultDetails.emplace(&rCell, std::move(aDetail));
    rCell.SetHasAddInResultDetail(true);
    return true;
}

bool ScDocument::ClearAddInResultDetail(ScFormulaCell& rCell)
{
    assert(&rCell.GetDocument() == this);
    assert(!IsThreadedGroupCalcInProgress());
    if (!rCell.HasAddInResultDetail())
        return false;
    maAddInResultDetails.erase(&rCell);
    rCell.SetHasAddInResultDetail(false);
    return true;
}

void ScDocument::CopyAddInResultDetail(const ScFormulaCell& rCell, ScFormulaCell& rClone)
{
    assert(&rClone.GetDocument() == this);
    const auto& rSource = rCell.GetDocument().maAddInResultDetails;
    const auto it = rSource.find(&rCell);
    if (it == rSource.end())
        return;
    // Copy first because cloning within the same document may rehash maAddInResultDetails.
    ScAddInResultDetail aDetail = it->second;
    maAddInResultDetails.insert_or_assign(&rClone, std::move(aDetail));
    rClone.SetHasAddInResultDetail(true);
}

OUString ScDocument::GetAddInErrorLine(const ScFormulaCell& rCell, FormulaError nErr) const
{
    const ScAddInResultDetail* pDetail = findAddInResultDetail(*this, rCell);
    if (!pDetail || nErr == FormulaError::NONE || pDetail->nError != nErr
        || isFormulaHidden(*this, rCell.aPos))
        return OUString();
    return firstShownLine(pDetail->aReason);
}

OUString ScDocument::GetAddInErrorDetails(const ScFormulaCell& rCell) const
{
    const ScAddInResultDetail* pDetail = findAddInResultDetail(*this, rCell);
    if (!pDetail || isFormulaHidden(*this, rCell.aPos))
        return OUString();
    return shownLines(pDetail->aDetails);
}

OUString ScDocument::GetAddInOutput(const ScFormulaCell& rCell) const
{
    const ScAddInResultDetail* pDetail = findAddInResultDetail(*this, rCell);
    if (!pDetail || isFormulaHidden(*this, rCell.aPos))
        return OUString();
    return shownLines(pDetail->aOutput);
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
