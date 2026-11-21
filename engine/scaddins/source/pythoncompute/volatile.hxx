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
#include <org/collaboraoffice/sheet/VolatileResultDetail.hpp>
#include <org/collaboraoffice/sheet/XVolatileResultClaim.hpp>
#include <org/collaboraoffice/sheet/XVolatileResultDetail.hpp>
#include <org/collaboraoffice/sheet/XVolatileResultHardRecalc.hpp>
#include <cppuhelper/implbase.hxx>
#include <sal/types.h>
#include <string>
#include <vector>

namespace co::pythoncompute
{
/** Async formula result: interim Busy error (#BUSY!), then modified() with the final Any. A
    failed result also carries why it failed (XVolatileResultDetail). */
class PythonComputeVolatileResult final
    : public cppu::WeakImplHelper<css::sheet::XVolatileResult,
                                  org::collaboraoffice::sheet::XVolatileResultHardRecalc,
                                  css::lang::XServiceInfo,
                                  org::collaboraoffice::sheet::XVolatileResultClaim,
                                  org::collaboraoffice::sheet::XVolatileResultDetail>
{
public:
    explicit PythonComputeVolatileResult(std::string sCacheKey);
    virtual ~PythonComputeVolatileResult() override;

    const std::string& cacheKey() const { return m_sCacheKey; }

    /** Sets the final value and tells the listeners. rDetail is why an error result failed (the
        reason the reply, coolwsd or this AddIn gave, and the traceback of a failed reply as its
        Details); empty for a success. Its Output is empty: stdout is not kept. */
    void finish(const cpo::uno::Any& aValue,
                const org::collaboraoffice::sheet::VolatileResultDetail& rDetail = {});
    /** Reopen a finished volatile to Busy, with no detail, without notifying listeners
     *  synchronously. Return the new generation for deferred notification. */
    sal_uInt64 reopenForRerun();
    /** Set a reused volatile to aValue and rDetail (as in finish()) without notifying listeners
     *  synchronously. Return the new generation for deferred notification. */
    sal_uInt64 finishDeferred(const cpo::uno::Any& aValue,
                              const org::collaboraoffice::sheet::VolatileResultDetail& rDetail);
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

    // XVolatileResultDetail
    /** Why a finished result failed. Empty while the result is pending, until the listeners are
        told the result of a rerun, and when it succeeded; the Blocked error carries none. */
    virtual org::collaboraoffice::sheet::VolatileResultDetail getDetail() override;

private:
    void notifyListeners(const cpo::uno::Any& aValue);

    std::string m_sCacheKey;
    std::vector<cpo::uno::Reference<css::sheet::XResultListener>> m_aListeners;
    cpo::uno::Any m_aCurrent;
    sal_uInt64 m_nGeneration = 0;
    bool m_bFinished = false;
    /// reopenForRerun() or finishDeferred() left the listeners untold of the current value
    bool m_bNotifyDeferred = false;
    org::collaboraoffice::sheet::VolatileResultDetail m_aDetail;
};

} // namespace co::pythoncompute

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
