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

#include <com/sun/star/sheet/XVolatileResult.hpp>
#include <com/sun/star/sheet/XResultListener.hpp>
#include <com/sun/star/sheet/ResultEvent.hpp>
#include <com/sun/star/lang/XServiceInfo.hpp>
#include <com/sun/star/table/CellAddress.hpp>
#include <org/collaboraoffice/sheet/XVolatileResultClaim.hpp>
#include <org/collaboraoffice/sheet/XVolatileResultHardRecalc.hpp>
#include <cppuhelper/implbase.hxx>
#include <sal/types.h>
#include <string>
#include <vector>

namespace co::pythoncompute
{
/** Async formula result: interim Busy error (#BUSY!), then modified() with the final Any. */
class PythonComputeVolatileResult final
    : public cppu::WeakImplHelper<css::sheet::XVolatileResult,
                                  org::collaboraoffice::sheet::XVolatileResultHardRecalc,
                                  css::lang::XServiceInfo,
                                  org::collaboraoffice::sheet::XVolatileResultClaim>
{
public:
    explicit PythonComputeVolatileResult(std::string sCacheKey);
    virtual ~PythonComputeVolatileResult() override;

    const std::string& cacheKey() const { return m_sCacheKey; }

    void finish(const cpo::uno::Any& aValue);
    /** Reopen a finished volatile to Busy without notifying listeners synchronously.
     *  Return the new generation for deferred notification. */
    sal_uInt64 reopenForRerun();
    /** Set a reused volatile to aValue without notifying listeners synchronously.
     *  Return the new generation for deferred notification. */
    sal_uInt64 finishDeferred(const cpo::uno::Any& aValue);
    /** Notify listeners with the current value only if generation still matches nGeneration. */
    void notifyIfGeneration(sal_uInt64 nGeneration);

    // XVolatileResult
    virtual void
    addResultListener(const cpo::uno::Reference<css::sheet::XResultListener>& xListener) override;
    virtual void removeResultListener(
        const cpo::uno::Reference<css::sheet::XResultListener>& xListener) override;

    // XVolatileResultHardRecalc
    void invalidateForHardRecalc(sal_Int16 nSheet) override;

    // XServiceInfo
    virtual OUString getImplementationName() override;
    virtual bool supportsService(const OUString& ServiceName) override;
    virtual cpo::uno::Sequence<OUString> getSupportedServiceNames() override;

    // XVolatileResultClaim
    bool claim(const css::table::CellAddress& rCell) override;

private:
    void notifyListeners(const cpo::uno::Any& aValue);

    std::string m_sCacheKey;
    std::vector<cpo::uno::Reference<css::sheet::XResultListener>> m_aListeners;
    cpo::uno::Any m_aCurrent;
    sal_uInt64 m_nGeneration = 0;
    bool m_bFinished = false;
};

} // namespace co::pythoncompute

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
