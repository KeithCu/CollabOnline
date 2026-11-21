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

#include "volatile.hxx"
#include "anyjson.hxx"
#include "bridge.hxx"

#include <cppuhelper/supportsservice.hxx>
#include <sal/log.hxx>
#include <vcl/svapp.hxx>
#include <algorithm>
#include <utility>

using namespace css;
using namespace cpo;
using namespace co::pythoncompute;

PythonComputeVolatileResult::PythonComputeVolatileResult(std::string sCacheKey)
    : m_sCacheKey(std::move(sCacheKey))
{
    // Interim value until the result comes: the Busy error, shown as #BUSY!.
    m_aCurrent = makeFormulaErrorAny(FormulaError::Busy);
}

PythonComputeVolatileResult::~PythonComputeVolatileResult() = default;

bool PythonComputeVolatileResult::claim(const table::CellAddress&)
{
    // Catch all exceptions because Calc calls claim() during interpretation.
    try
    {
        return claimResult(this);
    }
    catch (...)
    {
        SAL_WARN("scaddins.pythoncompute", "claim: exception");
        return false;
    }
}

// Until the listeners are told, Calc's listener still holds the value before the rerun, which
// this detail does not belong to.
org::collaboraoffice::sheet::VolatileResultDetail PythonComputeVolatileResult::getDetail()
{
    return m_bNotifyDeferred ? org::collaboraoffice::sheet::VolatileResultDetail() : m_aDetail;
}

void PythonComputeVolatileResult::finish(
    const cpo::uno::Any& aValue, const org::collaboraoffice::sheet::VolatileResultDetail& rDetail)
{
    // Listener and result state are SolarMutex-only. Callers already hold it; the guard
    // keeps ScAddInListener::modified -> TrackFormulas safe if one ever does not.
    SolarMutexGuard aGuard;
    if (m_bFinished)
    {
        SAL_INFO("scaddins.pythoncompute", "finish: already finished, ignoring");
        return;
    }
    m_bFinished = true;
    m_bNotifyDeferred = false;
    m_aDetail = rDetail;
    m_aCurrent = aValue;
    ++m_nGeneration;

    SAL_INFO("scaddins.pythoncompute",
             "finish: notify under SolarMutexGuard listeners=" << m_aListeners.size());
    notifyListeners(aValue);
}

sal_uInt64 PythonComputeVolatileResult::reopenForRerun()
{
    SolarMutexGuard aGuard;
    m_bFinished = false;
    m_bNotifyDeferred = true;
    m_aDetail = org::collaboraoffice::sheet::VolatileResultDetail();
    m_aCurrent = makeFormulaErrorAny(FormulaError::Busy);
    return ++m_nGeneration;
}

sal_uInt64 PythonComputeVolatileResult::finishDeferred(
    const cpo::uno::Any& aValue, const org::collaboraoffice::sheet::VolatileResultDetail& rDetail)
{
    SolarMutexGuard aGuard;
    m_bFinished = true;
    m_bNotifyDeferred = true;
    m_aDetail = rDetail;
    m_aCurrent = aValue;
    return ++m_nGeneration;
}

void PythonComputeVolatileResult::notifyIfGeneration(sal_uInt64 nGeneration)
{
    SolarMutexGuard aGuard;
    if (m_nGeneration != nGeneration)
        return;
    m_bNotifyDeferred = false;
    notifyListeners(m_aCurrent);
}

void PythonComputeVolatileResult::notifyListeners(const cpo::uno::Any& aValue)
{
    const std::vector<uno::Reference<sheet::XResultListener>> aCopy = m_aListeners;
    sheet::ResultEvent aEvent;
    aEvent.Source = getXWeak();
    aEvent.Value = aValue;
    for (const auto& xLis : aCopy)
    {
        if (!xLis.is())
            continue;
        // One throwing listener must not starve the others.
        try
        {
            xLis->modified(aEvent);
        }
        catch (...)
        {
            SAL_WARN("scaddins.pythoncompute", "result listener: exception");
        }
    }
}

void PythonComputeVolatileResult::addResultListener(
    const uno::Reference<sheet::XResultListener>& xListener)
{
    if (!xListener.is())
        return;
    // Same Solar requirement as finish(): ScAddInListener::modified → TrackFormulas.
    SolarMutexGuard aSolar;
    m_aListeners.push_back(xListener);
    const cpo::uno::Any aCurrent = m_aCurrent;
    sheet::ResultEvent aEvent;
    aEvent.Source = getXWeak();
    aEvent.Value = aCurrent;
    // Always push current value (including the interim Busy error) so the cell paints it.
    try
    {
        xListener->modified(aEvent);
    }
    catch (const cpo::uno::RuntimeException&)
    {
        // The caller sees the add fail, so do not keep the listener registered.
        if (!m_aListeners.empty() && m_aListeners.back() == xListener)
            m_aListeners.pop_back();
        throw;
    }
    catch (...)
    {
        SAL_WARN("scaddins.pythoncompute", "addResultListener: listener exception");
    }
}

void PythonComputeVolatileResult::removeResultListener(
    const uno::Reference<sheet::XResultListener>& xListener)
{
    SolarMutexGuard aSolar;
    auto& v = m_aListeners;
    v.erase(std::remove_if(
                v.begin(), v.end(),
                [&](const uno::Reference<sheet::XResultListener>& x) { return x == xListener; }),
            v.end());
}

void PythonComputeVolatileResult::invalidateForHardRecalc(sal_Int16 nSheet)
{
    co::pythoncompute::invalidateForHardRecalc(this, nSheet);
}

OUString PythonComputeVolatileResult::getImplementationName()
{
    return u"org.collaboraoffice.sheet.addin.PythonComputeVolatileResult"_ustr;
}

bool PythonComputeVolatileResult::supportsService(const OUString& ServiceName)
{
    return cppu::supportsService(this, ServiceName);
}

cpo::uno::Sequence<OUString> PythonComputeVolatileResult::getSupportedServiceNames()
{
    return { u"com.sun.star.sheet.VolatileResult"_ustr };
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
