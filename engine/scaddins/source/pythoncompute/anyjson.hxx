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

/*
 * Convert Calc AddIn Anys ↔ dumb JSON (numbers / strings / null / nested lists).
 */

#pragma once

#include <cpo/uno/Any.hxx>
#include <cpo/uno/Sequence.hxx>
#include <formula/errorcodes.hxx>
#include <rtl/ustring.hxx>
#include <sal/types.h>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace co::pythoncompute
{
/** Cell formula error for ScUnoAddInCall::SetResult: void → #N/A; else CreateDoubleError. */
SAL_DLLPUBLIC_EXPORT cpo::uno::Any makeFormulaErrorAny(FormulaError e);

/** Serialize aData as JSON: one value directly, or several as an array. Empty means no data
 *  argument, which differs from a null argument. A range is a list of rows, so 1×N and N×1 keep
 *  their orientation. */
SAL_DLLPUBLIC_EXPORT std::string buildDataJson(const cpo::uno::Sequence<cpo::uno::Any>& aData);

/** The first unpaired UTF-16 surrogate in a request's code, init script or data arguments. */
struct UnpairedSurrogate
{
    std::u16string_view argument;
    sal_Unicode unit = 0;
};

/** The first of sCode, sInitScript and the data arguments rData, in this order, that holds an
 *  unpaired UTF-16 surrogate, and the first one it holds. nullopt when none does. */
SAL_DLLPUBLIC_EXPORT std::optional<UnpairedSurrogate>
findUnpairedSurrogate(std::u16string_view sCode, std::u16string_view sInitScript,
                      const cpo::uno::Sequence<cpo::uno::Any>& rData);

/** How a service result envelope was classified. Every kind sets ReplyResult::aValue to a cell
 *  value. */
enum class ResultKind
{
    Ok, ///< a result value
    ServiceError, ///< the user's code failed, or its reply cannot be parsed: deterministic,
                  ///< cached like Ok
    ImageRefused, ///< the first image lacks a data_b64 string, fails decode or bounds, or
                  ///< cannot allocate a bitmap: deterministic, cached like Ok
    TransientError, ///< retried later: a coolwsd "transient":true error, an image over the
                    ///< byte bound, std::bad_alloc thrown during decode, or a reply for no
                    ///< pending request (dropped by the caller)
};

/** Parsed service reply returned by jsonResultToAny(). */
struct ReplyResult
{
    ResultKind eKind = ResultKind::ServiceError;
    cpo::uno::Any aValue;
    /// Why the result failed: the reply's error text, or the AddIn's own reason; empty for a
    /// success. An error text from the reply is cut to 8192 UTF-16 code units and an ellipsis.
    OUString sError;
    /// The reply's string "traceback", cut like sError; empty unless the reply failed with one.
    OUString sTraceback;
    /// Top-level string "id", or empty if none. Kept on a parse error or exception.
    OUString sId;
    /// True when the service reported "session_reset": true (lost or evicted namespace).
    bool bSessionReset = false;
};

/**
 * Parse jsonUtf8 into a ReplyResult, decoding the first "images" entry to an XGraphic
 * instead of "result". Keeps any "id" read before an error. Sets #N/A and TransientError
 * without decoding if rIsPending returns false.
 */
SAL_DLLPUBLIC_EXPORT ReplyResult jsonResultToAny(
    std::string_view jsonUtf8, const std::function<bool(const OUString&)>& rIsPending = nullptr);
} // namespace co::pythoncompute

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
