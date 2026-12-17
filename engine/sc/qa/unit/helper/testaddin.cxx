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

#include "testaddin.hxx"

#include <addincol.hxx>
#include <global.hxx>

#include <com/sun/star/lang/IllegalArgumentException.hpp>
#include <com/sun/star/lang/XMultiServiceFactory.hpp>
#include <com/sun/star/lang/XServiceInfo.hpp>
#include <com/sun/star/sheet/ResultEvent.hpp>
#include <comphelper/processfactory.hxx>
#include <cppuhelper/supportsservice.hxx>
#include <cppuhelper/weak.hxx>

#include <utility>

namespace
{
class TestAddInFactory final
    : public cppu::WeakImplHelper<css::lang::XSingleComponentFactory, css::lang::XServiceInfo>
{
public:
    explicit TestAddInFactory(rtl::Reference<TestAddIn> xAddIn)
        : mxAddIn(std::move(xAddIn))
    {
    }

    // XSingleComponentFactory
    cpo::uno::Reference<cpo::uno::XInterface> createInstanceWithContext(
        const cpo::uno::Reference<cpo::uno::XComponentContext>&) override
    {
        return cppu::getXWeak(mxAddIn.get());
    }
    cpo::uno::Reference<cpo::uno::XInterface> createInstanceWithArgumentsAndContext(
        const cpo::uno::Sequence<cpo::uno::Any>&,
        const cpo::uno::Reference<cpo::uno::XComponentContext>&) override
    {
        return cppu::getXWeak(mxAddIn.get());
    }

    // XServiceInfo
    OUString getImplementationName() override { return TestAddIn::SERVICE_NAME; }
    bool supportsService(const OUString& rServiceName) override
    {
        return cppu::supportsService(this, rServiceName);
    }
    cpo::uno::Sequence<OUString> getSupportedServiceNames() override
    {
        return { u"com.sun.star.sheet.AddIn"_ustr, TestAddIn::SERVICE_NAME };
    }

private:
    rtl::Reference<TestAddIn> mxAddIn;
};
}

TestVolatileResult::TestVolatileResult(
    cpo::uno::Any aInitialValue, org::collaboraoffice::sheet::VolatileResultDetail aDetail)
    : maCurrent(std::move(aInitialValue))
    , maDetail(std::move(aDetail))
{
}

void TestVolatileResult::finish(cpo::uno::Any aValue,
                                org::collaboraoffice::sheet::VolatileResultDetail aDetail)
{
    maCurrent = std::move(aValue);
    maDetail = std::move(aDetail);
    const std::vector<cpo::uno::Reference<css::sheet::XResultListener>> aCopy = maListeners;
    css::sheet::ResultEvent aEvent;
    aEvent.Source = cppu::getXWeak(this);
    aEvent.Value = maCurrent;
    for (const auto& xListener : aCopy)
        xListener->modified(aEvent);
}

void TestVolatileResult::addResultListener(
    const cpo::uno::Reference<css::sheet::XResultListener>& rListener)
{
    if (!rListener.is())
        return;
    maListeners.push_back(rListener);
    css::sheet::ResultEvent aEvent;
    aEvent.Source = cppu::getXWeak(this);
    aEvent.Value = maCurrent;
    rListener->modified(aEvent);
}

void TestVolatileResult::removeResultListener(
    const cpo::uno::Reference<css::sheet::XResultListener>& rListener)
{
    std::erase(maListeners, rListener);
}

bool TestVolatileResult::claim(const css::table::CellAddress& rCell)
{
    ++mnClaimCount;
    maClaimedCells.push_back(rCell);
    return mbClaimAnswer;
}

org::collaboraoffice::sheet::VolatileResultDetail TestVolatileResult::getDetail()
{
    return maDetail;
}

TestAddIn::TestAddIn(sal_Int32 nCallCapabilities, sal_Int32 nArrayCapabilities)
    : mnCallCapabilities(nCallCapabilities)
    , mnArrayCapabilities(nArrayCapabilities)
    , maDataArray{ { cpo::uno::Any(7.0) } }
{
}

OUString TestAddIn::getProgrammaticFuntionName(const OUString& rDisplayName)
{
    if (rDisplayName == "TESTFN")
        return CALL_FUNC_NAME;
    if (rDisplayName == "TESTARRAY")
        return ARRAY_FUNC_NAME;
    return rDisplayName;
}

OUString TestAddIn::getDisplayFunctionName(const OUString& rProgrammaticName)
{
    if (rProgrammaticName == CALL_FUNC_NAME)
        return u"TESTFN"_ustr;
    if (rProgrammaticName == ARRAY_FUNC_NAME)
        return u"TESTARRAY"_ustr;
    return rProgrammaticName;
}

OUString TestAddIn::getFunctionDescription(const OUString&) { return OUString(); }

OUString TestAddIn::getDisplayArgumentName(const OUString&, sal_Int32) { return OUString(); }

OUString TestAddIn::getArgumentDescription(const OUString&, sal_Int32) { return OUString(); }

OUString TestAddIn::getProgrammaticCategoryName(const OUString&) { return u"Add-In"_ustr; }

OUString TestAddIn::getDisplayCategoryName(const OUString&) { return u"Add-In"_ustr; }

void TestAddIn::setLocale(const css::lang::Locale&) {}

css::lang::Locale TestAddIn::getLocale() { return css::lang::Locale(); }

OUString TestAddIn::getServiceName() { return SERVICE_NAME; }

sal_Int32 TestAddIn::getFunctionCapabilities(const OUString& rProgrammaticName)
{
    if (rProgrammaticName == CALL_FUNC_NAME)
        return mnCallCapabilities;
    if (rProgrammaticName == ARRAY_FUNC_NAME)
        return mnArrayCapabilities;
    return 0;
}

void TestAddIn::setVolatileResult(
    const cpo::uno::Reference<css::sheet::XVolatileResult>& rResult)
{
    mxDefaultResult = rResult;
}

void TestAddIn::setVolatileResult(
    const OUString& rKey, const cpo::uno::Reference<css::sheet::XVolatileResult>& rResult)
{
    maKeyedResults.insert_or_assign(rKey, rResult);
}

cpo::uno::Any TestAddIn::callFunction(const OUString& rName,
                                      const cpo::uno::Sequence<cpo::uno::Any>& rArguments)
{
    ++mnCallCount;
    maLastCallArguments = rArguments;
    if (mnThrowFromCall > 0 && mnCallCount >= mnThrowFromCall)
        throw css::lang::IllegalArgumentException();
    if (const auto it = maKeyedResults.find(rName); it != maKeyedResults.end())
        return cpo::uno::Any(it->second);
    if (mxDefaultResult.is())
        return cpo::uno::Any(mxDefaultResult);
    return cpo::uno::Any(42.0);
}

cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> TestAddIn::getDataArray()
{
    return maDataArray;
}

void TestAddIn::setDataArray(const cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>>& rArray)
{
    maDataArray = rArray;
}

ScopedTestAddIn::ScopedTestAddIn(sal_Int32 nCallCapabilities, sal_Int32 nArrayCapabilities)
    : mxAddIn(new TestAddIn(nCallCapabilities, nArrayCapabilities))
    , mxServiceManager(comphelper::getProcessServiceFactory(), cpo::uno::UNO_QUERY_THROW)
    , mxFactory(new TestAddInFactory(mxAddIn))
{
    mxServiceManager->insert(cpo::uno::Any(mxFactory));
    ScGlobal::GetAddInCollection()->Clear();
}

ScopedTestAddIn::~ScopedTestAddIn()
{
    mxServiceManager->remove(cpo::uno::Any(mxFactory));
    ScGlobal::GetAddInCollection()->Clear();
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
