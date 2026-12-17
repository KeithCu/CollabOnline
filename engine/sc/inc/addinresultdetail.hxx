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

#include <rtl/ustring.hxx>
#include <sal/types.h>

enum class FormulaError : sal_uInt16;

/**
 * Failure detail and output from XVolatileResultDetail.
 * A non-error result leaves aReason and aDetails empty and nError as NONE.
 */
struct ScAddInResultDetail
{
    OUString aReason;
    OUString aDetails;
    FormulaError nError{};
    OUString aOutput;

    bool operator==(const ScAddInResultDetail&) const = default;
};

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
