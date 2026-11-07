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

#pragma once

#include "volatile.hxx"

#include <com/sun/star/table/CellAddress.hpp>
#include <cpo/uno/Any.hxx>
#include <cpo/uno/Sequence.hxx>
#include <rtl/ref.hxx>
#include <sal/types.h>

#include <string_view>

namespace co::pythoncompute
{
/** Per-request overhead added to code and data in hand-off and held budgets, not against
 *  max_payload_bytes. Covers at least what coolwsd adds: meta part, multipart framing, and id.
 *  This bounds many tiny requests too. */
constexpr sal_Int64 kRequestOverheadBytes = 1024;

/** Return the volatile for rCell, sCode, and aData: cached, or pending with a queued request.
 *  Caller must hold no lock other than SolarMutex. */
rtl::Reference<PythonComputeVolatileResult>
startCompute(const css::table::CellAddress& rCell, std::u16string_view sCode,
             const cpo::uno::Sequence<cpo::uno::Any>& aData);

/** Mark pVol's cache entry to rerun on the next recalc when nSheet < 0 or matches its sheet. */
void invalidateForHardRecalc(const PythonComputeVolatileResult* pVol, sal_Int16 nSheet);
} // namespace co::pythoncompute

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
