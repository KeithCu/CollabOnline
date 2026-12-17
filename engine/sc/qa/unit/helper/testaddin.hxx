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

#include "scqahelperdllapi.h"

#include <com/sun/star/container/XSet.hpp>
#include <com/sun/star/lang/Locale.hpp>
#include <com/sun/star/lang/XServiceName.hpp>
#include <com/sun/star/lang/XSingleComponentFactory.hpp>
#include <com/sun/star/sheet/XAddIn.hpp>
#include <com/sun/star/sheet/XCellRangeData.hpp>
#include <com/sun/star/sheet/XFunctionAccess.hpp>
#include <cppuhelper/implbase.hxx>
#include <cpo/uno/Any.hxx>
#include <cpo/uno/Sequence.hxx>
#include <org/collaboraoffice/sheet/XAddInFunctionCapabilities.hpp>
#include <rtl/ref.hxx>
#include <rtl/ustring.hxx>

/** Generic Calc add-in used by unit tests.
    Exposes two spreadsheet functions through standard UNO interfaces:
    - TESTFN (callFunction: string, sequence<any> -> any)
    - TESTARRAY (getDataArray: () -> sequence<sequence<any>>) */
class SCQAHELPER_DLLPUBLIC TestAddIn final
    : public cppu::WeakImplHelper<css::sheet::XAddIn, css::lang::XServiceName,
                                  org::collaboraoffice::sheet::XAddInFunctionCapabilities,
                                  css::sheet::XFunctionAccess, css::sheet::XCellRangeData>
{
public:
    static constexpr OUString SERVICE_NAME = u"sc.qa.TestAddIn"_ustr;
    static constexpr OUString CALL_FUNC_NAME = u"callFunction"_ustr;
    static constexpr OUString ARRAY_FUNC_NAME = u"getDataArray"_ustr;

    explicit TestAddIn(sal_Int32 nCallCapabilities = 0, sal_Int32 nArrayCapabilities = 0);

    sal_Int32 getCallCount() const { return mnCallCount; }
    const cpo::uno::Sequence<cpo::uno::Any>& getLastCallArguments() const
    {
        return maLastCallArguments;
    }

    // XAddIn
    OUString getProgrammaticFuntionName(const OUString& rDisplayName) override;
    OUString getDisplayFunctionName(const OUString& rProgrammaticName) override;
    OUString getFunctionDescription(const OUString& rProgrammaticName) override;
    OUString getDisplayArgumentName(const OUString& rProgrammaticName,
                                    sal_Int32 nArgument) override;
    OUString getArgumentDescription(const OUString& rProgrammaticName,
                                    sal_Int32 nArgument) override;
    OUString getProgrammaticCategoryName(const OUString& rProgrammaticName) override;
    OUString getDisplayCategoryName(const OUString& rProgrammaticName) override;

    // XLocalizable
    void setLocale(const css::lang::Locale& rLocale) override;
    css::lang::Locale getLocale() override;

    // XServiceName
    OUString getServiceName() override;

    // XAddInFunctionCapabilities
    sal_Int32 getFunctionCapabilities(const OUString& rProgrammaticName) override;

    // XFunctionAccess
    cpo::uno::Any callFunction(const OUString& rName,
                               const cpo::uno::Sequence<cpo::uno::Any>& rArguments) override;

    // XCellRangeData
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> getDataArray() override;
    void setDataArray(const cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>>& rArray) override;

private:
    sal_Int32 mnCallCapabilities;
    sal_Int32 mnArrayCapabilities;
    sal_Int32 mnCallCount = 0;
    cpo::uno::Sequence<cpo::uno::Any> maLastCallArguments;
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> maDataArray;
};

/** Registers a TestAddIn in the process service manager and clears ScGlobal::GetAddInCollection()
    so Calc reads it; unregisters and clears again on destruction. */
class SCQAHELPER_DLLPUBLIC ScopedTestAddIn final
{
public:
    explicit ScopedTestAddIn(sal_Int32 nCallCapabilities = 0, sal_Int32 nArrayCapabilities = 0);
    ~ScopedTestAddIn();

    ScopedTestAddIn(const ScopedTestAddIn&) = delete;
    ScopedTestAddIn& operator=(const ScopedTestAddIn&) = delete;

    TestAddIn& get() const { return *mxAddIn; }

private:
    rtl::Reference<TestAddIn> mxAddIn;
    cpo::uno::Reference<css::container::XSet> mxServiceManager;
    cpo::uno::Reference<css::lang::XSingleComponentFactory> mxFactory;
};

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
