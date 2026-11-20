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

#include "helper/qahelper.hxx"

#include <addincol.hxx>
#include <addinlis.hxx>
#include <formulacell.hxx>
#include <funcdesc.hxx>
#include <funcuno.hxx>
#include <global.hxx>
#include <scopetools.hxx>
#include <simpleformulacalc.hxx>

#include <com/sun/star/beans/PropertyAttribute.hpp>
#include <com/sun/star/beans/XPropertyContainer.hpp>
#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/container/XSet.hpp>
#include <com/sun/star/document/XDocumentProperties.hpp>
#include <com/sun/star/document/XDocumentPropertiesSupplier.hpp>
#include <com/sun/star/lang/Locale.hpp>
#include <com/sun/star/lang/XServiceInfo.hpp>
#include <com/sun/star/lang/XServiceName.hpp>
#include <com/sun/star/lang/XSingleComponentFactory.hpp>
#include <com/sun/star/sheet/ResultEvent.hpp>
#include <com/sun/star/sheet/XAddIn.hpp>
#include <com/sun/star/sheet/XFunctionAccess.hpp>
#include <com/sun/star/sheet/XResultListener.hpp>
#include <com/sun/star/sheet/XSheetAuditing.hpp>
#include <com/sun/star/sheet/XVolatileResult.hpp>
#include <com/sun/star/table/CellAddress.hpp>
#include <comphelper/processfactory.hxx>
#include <comphelper/scopeguard.hxx>
#include <cppuhelper/implbase.hxx>
#include <cppuhelper/supportsservice.hxx>
#include <cppuhelper/weak.hxx>
#include <cpo/reflection/XIdlClass.hpp>
#include <cpo/reflection/XIdlMethod.hpp>
#include <cpo/uno/Any.hxx>
#include <cpo/uno/RuntimeException.hpp>
#include <cpo/uno/Sequence.hxx>
#include <org/collaboraoffice/sheet/XVolatileResultHardRecalc.hpp>
#include <rtl/ref.hxx>
#include <rtl/ustring.hxx>

#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
class TestVolatileResult final
    : public cppu::WeakImplHelper<css::sheet::XVolatileResult,
                                  org::collaboraoffice::sheet::XVolatileResultHardRecalc>
{
public:
    explicit TestVolatileResult(cpo::uno::Any aInitialValue)
        : maCurrent(std::move(aInitialValue))
    {
    }

    void setOnHardRecalc(std::function<void(sal_Int16)> aCallback)
    {
        maOnHardRecalc = std::move(aCallback);
    }

    const std::vector<sal_Int16>& getHardRecalcSheets() const { return maHardRecalcSheets; }

    // XVolatileResult
    void addResultListener(
        const cpo::uno::Reference<css::sheet::XResultListener>& rListener) override
    {
        if (!rListener.is())
            return;
        css::sheet::ResultEvent aEvent;
        aEvent.Source = cppu::getXWeak(this);
        aEvent.Value = maCurrent;
        rListener->modified(aEvent);
    }

    void removeResultListener(const cpo::uno::Reference<css::sheet::XResultListener>&) override {}

    // XVolatileResultHardRecalc
    void invalidateForHardRecalc(sal_Int16 nSheet) override
    {
        maHardRecalcSheets.push_back(nSheet);
        if (maOnHardRecalc)
            maOnHardRecalc(nSheet);
    }

private:
    cpo::uno::Any maCurrent;
    std::vector<sal_Int16> maHardRecalcSheets;
    std::function<void(sal_Int16)> maOnHardRecalc;
};

class PlainVolatileResult final : public cppu::WeakImplHelper<css::sheet::XVolatileResult>
{
public:
    explicit PlainVolatileResult(cpo::uno::Any aInitialValue)
        : maCurrent(std::move(aInitialValue))
    {
    }

    void addResultListener(
        const cpo::uno::Reference<css::sheet::XResultListener>& rListener) override
    {
        if (!rListener.is())
            return;
        css::sheet::ResultEvent aEvent;
        aEvent.Source = cppu::getXWeak(this);
        aEvent.Value = maCurrent;
        rListener->modified(aEvent);
    }

    void removeResultListener(const cpo::uno::Reference<css::sheet::XResultListener>&) override {}

private:
    cpo::uno::Any maCurrent;
};

// Test add-in exposing TESTCELLPOS (receives the calling cell address) and
// TESTVOL (returns a keyed volatile result or a constant).
class TestCallerCellAddIn final
    : public cppu::WeakImplHelper<css::sheet::XAddIn, css::lang::XServiceName,
                                  css::sheet::XSheetAuditing, css::sheet::XFunctionAccess>
{
public:
    static constexpr OUString SERVICE_NAME = u"sc.qa.TestCallerCellAddIn"_ustr;
    static constexpr OUString CELLPOS_FUNC_NAME = u"showErrors"_ustr;
    static constexpr OUString NOARG_FUNC_NAME = u"showInvalid"_ustr;
    static constexpr OUString VOL_FUNC_NAME = u"callFunction"_ustr;

    const std::vector<css::table::CellAddress>& getCellPosHistory() const
    {
        return maCellPosHistory;
    }

    void clearCellPosHistory() { maCellPosHistory.clear(); }

    sal_Int32 getCallCount() const { return mnCallCount; }

    void setVolatileResult(const OUString& rKey,
                           const cpo::uno::Reference<css::sheet::XVolatileResult>& rResult)
    {
        maKeyedResults.insert_or_assign(rKey, rResult);
    }

    // XAddIn
    OUString getProgrammaticFuntionName(const OUString& rDisplayName) override
    {
        if (rDisplayName == "TESTCELLPOS")
            return CELLPOS_FUNC_NAME;
        if (rDisplayName == "TESTVOL")
            return VOL_FUNC_NAME;
        return rDisplayName;
    }

    OUString getDisplayFunctionName(const OUString& rProgrammaticName) override
    {
        if (rProgrammaticName == CELLPOS_FUNC_NAME)
            return u"TESTCELLPOS"_ustr;
        if (rProgrammaticName == VOL_FUNC_NAME)
            return u"TESTVOL"_ustr;
        return rProgrammaticName;
    }

    OUString getFunctionDescription(const OUString&) override { return OUString(); }
    OUString getDisplayArgumentName(const OUString&, sal_Int32) override { return OUString(); }
    OUString getArgumentDescription(const OUString&, sal_Int32) override { return OUString(); }
    OUString getProgrammaticCategoryName(const OUString&) override { return u"Add-In"_ustr; }
    OUString getDisplayCategoryName(const OUString&) override { return u"Add-In"_ustr; }

    // XLocalizable
    void setLocale(const css::lang::Locale&) override {}
    css::lang::Locale getLocale() override { return css::lang::Locale(); }

    // XServiceName
    OUString getServiceName() override { return SERVICE_NAME; }

    // XSheetAuditing
    bool hideDependents(const css::table::CellAddress&) override { return false; }
    bool hidePrecedents(const css::table::CellAddress&) override { return false; }
    bool showDependents(const css::table::CellAddress&) override { return false; }
    bool showPrecedents(const css::table::CellAddress&) override { return false; }
    bool showErrors(const css::table::CellAddress& rPosition) override
    {
        maCellPosHistory.push_back(rPosition);
        return true;
    }
    bool showInvalid() override { return false; }
    void clearArrows() override {}

    // XFunctionAccess
    cpo::uno::Any callFunction(const OUString& rName,
                               const cpo::uno::Sequence<cpo::uno::Any>&) override
    {
        ++mnCallCount;
        if (const auto it = maKeyedResults.find(rName); it != maKeyedResults.end())
            return cpo::uno::Any(it->second);
        return cpo::uno::Any(42.0);
    }

private:
    sal_Int32 mnCallCount = 0;
    std::vector<css::table::CellAddress> maCellPosHistory;
    std::unordered_map<OUString, cpo::uno::Reference<css::sheet::XVolatileResult>> maKeyedResults;
};

class TestCallerCellAddInFactory final
    : public cppu::WeakImplHelper<css::lang::XSingleComponentFactory, css::lang::XServiceInfo>
{
public:
    explicit TestCallerCellAddInFactory(rtl::Reference<TestCallerCellAddIn> xAddIn)
        : mxAddIn(std::move(xAddIn))
    {
    }

    cpo::uno::Reference<cpo::uno::XInterface>
    createInstanceWithContext(const cpo::uno::Reference<cpo::uno::XComponentContext>&) override
    {
        return cppu::getXWeak(mxAddIn.get());
    }

    cpo::uno::Reference<cpo::uno::XInterface> createInstanceWithArgumentsAndContext(
        const cpo::uno::Sequence<cpo::uno::Any>&,
        const cpo::uno::Reference<cpo::uno::XComponentContext>&) override
    {
        return cppu::getXWeak(mxAddIn.get());
    }

    OUString getImplementationName() override { return TestCallerCellAddIn::SERVICE_NAME; }

    bool supportsService(const OUString& rServiceName) override
    {
        return cppu::supportsService(this, rServiceName);
    }

    cpo::uno::Sequence<OUString> getSupportedServiceNames() override
    {
        return { u"com.sun.star.sheet.AddIn"_ustr, TestCallerCellAddIn::SERVICE_NAME };
    }

private:
    rtl::Reference<TestCallerCellAddIn> mxAddIn;
};

class ScopedTestCallerCellAddIn final
{
public:
    ScopedTestCallerCellAddIn()
        : mxAddIn(new TestCallerCellAddIn)
        , mxServiceManager(comphelper::getProcessServiceFactory(), cpo::uno::UNO_QUERY_THROW)
        , mxFactory(new TestCallerCellAddInFactory(mxAddIn))
    {
        mxServiceManager->insert(cpo::uno::Any(mxFactory));
        ScGlobal::GetAddInCollection()->Clear();
    }

    ~ScopedTestCallerCellAddIn()
    {
        mxServiceManager->remove(cpo::uno::Any(mxFactory));
        ScGlobal::GetAddInCollection()->Clear();
    }

    ScopedTestCallerCellAddIn(const ScopedTestCallerCellAddIn&) = delete;
    ScopedTestCallerCellAddIn& operator=(const ScopedTestCallerCellAddIn&) = delete;

    TestCallerCellAddIn& get() const { return *mxAddIn; }

private:
    rtl::Reference<TestCallerCellAddIn> mxAddIn;
    cpo::uno::Reference<css::container::XSet> mxServiceManager;
    cpo::uno::Reference<css::lang::XSingleComponentFactory> mxFactory;
};

class RecordingIdlMethod final : public cppu::WeakImplHelper<cpo::reflection::XIdlMethod>
{
public:
    cpo::uno::Reference<cpo::reflection::XIdlClass> getDeclaringClass() override { return {}; }
    OUString getName() override { return u"recording"_ustr; }
    cpo::uno::Reference<cpo::reflection::XIdlClass> getReturnType() override { return {}; }
    cpo::uno::Sequence<cpo::uno::Reference<cpo::reflection::XIdlClass>>
    getParameterTypes() override
    {
        return {};
    }
    cpo::uno::Sequence<cpo::reflection::ParamInfo> getParameterInfos() override { return {}; }
    cpo::uno::Sequence<cpo::uno::Reference<cpo::reflection::XIdlClass>>
    getExceptionTypes() override
    {
        return {};
    }
    cpo::reflection::MethodMode getMode() override { return cpo::reflection::MethodMode_TWOWAY; }
    cpo::uno::Any invoke(const cpo::uno::Any&, cpo::uno::Sequence<cpo::uno::Any>& rArgs) override
    {
        ++mnInvokeCount;
        maLastArgs = rArgs;
        if (maOnInvoke)
            maOnInvoke(rArgs);
        return cpo::uno::Any(42.0);
    }

    sal_Int32 mnInvokeCount = 0;
    cpo::uno::Sequence<cpo::uno::Any> maLastArgs;
    std::function<void(const cpo::uno::Sequence<cpo::uno::Any>&)> maOnInvoke;
};

void assertCellAddress(const char* pContext, sal_Int16 nSheet, sal_Int32 nCol, sal_Int32 nRow,
                       const css::table::CellAddress& rActual)
{
    CPPUNIT_ASSERT_EQUAL_MESSAGE(pContext, nSheet, rActual.Sheet);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(pContext, nCol, rActual.Column);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(pContext, nRow, rActual.Row);
}
}

class TestAddInCallerCellRecalc : public ScUcalcTestBase
{
};

// Caller cell address

// A calling cell address parameter should be hidden from the add-in's visible
// argument list and Function Wizard signature.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testCallerCellHiddenFromSignature)
{
    ScopedTestCallerCellAddIn aAddIn;

    ScUnoAddInCollection* pColl = ScGlobal::GetAddInCollection();

    const ScUnoAddInFuncData* pCellPosData = pColl->GetFuncData(
        TestCallerCellAddIn::SERVICE_NAME + "." + TestCallerCellAddIn::CELLPOS_FUNC_NAME, true);
    CPPUNIT_ASSERT(pCellPosData);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), pCellPosData->GetCallerCellPos());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(-1), pCellPosData->GetCallerPos());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), pCellPosData->GetArgumentCount());

    ScFuncDesc aDesc;
    CPPUNIT_ASSERT(ScUnoAddInCollection::FillFunctionDescFromData(*pCellPosData, aDesc, true));
    CPPUNIT_ASSERT_EQUAL(sal_uInt32(0), aDesc.getParameterCount());
    CPPUNIT_ASSERT_EQUAL(sal_uInt16(0), aDesc.nArgCount);

    // A function without a calling cell parameter should report no caller cell position.
    const ScUnoAddInFuncData* pNoArgData = pColl->GetFuncData(
        TestCallerCellAddIn::SERVICE_NAME + "." + TestCallerCellAddIn::NOARG_FUNC_NAME, true);
    CPPUNIT_ASSERT(pNoArgData);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(-1), pNoArgData->GetCallerCellPos());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(-1), pNoArgData->GetCallerPos());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), pNoArgData->GetArgumentCount());
}

// An add-in function in document cells should receive each cell's sheet, column
// and row, updated after row insertion and deletion.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testCallerCellPassedForDocumentCells)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    m_pDoc->InsertTab(1, u"Sheet2"_ustr);

    ScopedTestCallerCellAddIn aAddIn;

    // Evaluate TESTCELLPOS() on two sheets.
    const ScAddress aB3(1, 2, 0);
    const ScAddress aSheet2C5(2, 4, 1);
    m_pDoc->SetString(aB3, u"=TESTCELLPOS()"_ustr);
    m_pDoc->SetString(aSheet2C5, u"=TESTCELLPOS()"_ustr);

    // A boolean add-in result reads as 0, so the cells are checked for errors only.
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB3));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aSheet2C5));
    CPPUNIT_ASSERT_EQUAL(size_t(2), aAddIn.get().getCellPosHistory().size());
    assertCellAddress("Sheet1.B3", 0, 1, 2, aAddIn.get().getCellPosHistory()[0]);
    assertCellAddress("Sheet2.C5", 1, 2, 4, aAddIn.get().getCellPosHistory()[1]);

    // Insert a row above B3 to shift the formula to B4. Recalculating should pass B4.
    CPPUNIT_ASSERT(m_pDoc->InsertRow(ScRange(0, 0, 0, m_pDoc->MaxCol(), 0, 0)));
    aAddIn.get().clearCellPosHistory();
    m_pDoc->CalcAll();
    const ScAddress aB4(1, 3, 0);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB4));
    CPPUNIT_ASSERT_EQUAL(size_t(2), aAddIn.get().getCellPosHistory().size());
    assertCellAddress("shifted Sheet1.B4", 0, 1, 3, aAddIn.get().getCellPosHistory()[0]);
    assertCellAddress("unchanged Sheet2.C5", 1, 2, 4, aAddIn.get().getCellPosHistory()[1]);

    // Delete the row to return the formula to B3. Recalculating should pass B3 again.
    m_pDoc->DeleteRow(ScRange(0, 0, 0, m_pDoc->MaxCol(), 0, 0));
    aAddIn.get().clearCellPosHistory();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB3));
    CPPUNIT_ASSERT_EQUAL(size_t(2), aAddIn.get().getCellPosHistory().size());
    assertCellAddress("restored Sheet1.B3", 0, 1, 2, aAddIn.get().getCellPosHistory()[0]);
    assertCellAddress("unchanged Sheet2.C5", 1, 2, 4, aAddIn.get().getCellPosHistory()[1]);
}

// Cells in a shared formula group should each pass their own row to the add-in.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testCallerCellSharedFormulaGroup)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    ScopedTestCallerCellAddIn aAddIn;

    const ScAddress aD1(3, 0, 0);
    const ScAddress aD2(3, 1, 0);
    const ScAddress aD3(3, 2, 0);
    m_pDoc->SetString(aD1, u"=TESTCELLPOS()"_ustr);
    m_pDoc->SetString(aD2, u"=TESTCELLPOS()"_ustr);
    m_pDoc->SetString(aD3, u"=TESTCELLPOS()"_ustr);

    const ScFormulaCell* pTop = m_pDoc->GetFormulaCell(aD1);
    CPPUNIT_ASSERT(pTop);
    CPPUNIT_ASSERT(pTop->IsShared());
    CPPUNIT_ASSERT_EQUAL(SCROW(3), pTop->GetSharedLength());

    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aD1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aD2));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aD3));
    CPPUNIT_ASSERT_EQUAL(size_t(3), aAddIn.get().getCellPosHistory().size());
    assertCellAddress("shared D1", 0, 3, 0, aAddIn.get().getCellPosHistory()[0]);
    assertCellAddress("shared D2", 0, 3, 1, aAddIn.get().getCellPosHistory()[1]);
    assertCellAddress("shared D3", 0, 3, 2, aAddIn.get().getCellPosHistory()[2]);
}

// Hidden caller and calling cell arguments should be inserted at their declared
// parameter positions in any order alongside visible and variadic arguments.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testCallerCellHiddenArgOrderWithCaller)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    ScopedTestCallerCellAddIn aAddIn;
    ScUnoAddInCollection* pColl = ScGlobal::GetAddInCollection();
    const OUString aVolFuncName
        = TestCallerCellAddIn::SERVICE_NAME + "." + TestCallerCellAddIn::VOL_FUNC_NAME;
    auto* pFuncData = const_cast<ScUnoAddInFuncData*>(pColl->GetFuncData(aVolFuncName, true));
    CPPUNIT_ASSERT(pFuncData);

    rtl::Reference<RecordingIdlMethod> xMethod(new RecordingIdlMethod);
    pFuncData->SetFunction(xMethod, cpo::uno::Any());

    const ScAddress aD4(3, 3, 0);

    // Calling cell address placed between two visible arguments.
    {
        const char* const pCase = "cell between visible";
        ScAddInArgDesc aDescs[2];
        aDescs[0].eType = SC_ADDINARG_DOUBLE;
        aDescs[0].bOptional = false;
        aDescs[1].eType = SC_ADDINARG_STRING;
        aDescs[1].bOptional = false;
        pFuncData->SetArguments(2, aDescs);
        pFuncData->SetCallerPos(-1);
        pFuncData->SetCallerCellPos(1);

        m_pDoc->SetString(aD4, u"=TESTVOL(7; \"ok\")"_ustr);
        ASSERT_DOUBLES_EQUAL_MESSAGE(pCase, 42.0, m_pDoc->GetValue(aD4));
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, sal_Int32(1), xMethod->mnInvokeCount);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, sal_Int32(3), xMethod->maLastArgs.getLength());

        double fUser0 = 0.0;
        css::table::CellAddress aCell;
        OUString aUser1;
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[0] >>= fUser0);
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[1] >>= aCell);
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[2] >>= aUser1);
        ASSERT_DOUBLES_EQUAL_MESSAGE(pCase, 7.0, fUser0);
        assertCellAddress(pCase, 0, 3, 3, aCell);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, u"ok"_ustr, aUser1);
    }

    // Caller object at slot 0 and calling cell address at slot 1, before visible arguments.
    {
        const char* const pCase = "caller then cell";
        pFuncData->SetCallerPos(0);
        pFuncData->SetCallerCellPos(1);

        m_pDoc->CalcAll();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, sal_Int32(2), xMethod->mnInvokeCount);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, sal_Int32(4), xMethod->maLastArgs.getLength());

        cpo::uno::Reference<css::beans::XPropertySet> xCaller;
        css::table::CellAddress aCell;
        double fUser0 = 0.0;
        OUString aUser1;
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[0] >>= xCaller);
        CPPUNIT_ASSERT_MESSAGE(pCase, xCaller.is());
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[1] >>= aCell);
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[2] >>= fUser0);
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[3] >>= aUser1);
        assertCellAddress(pCase, 0, 3, 3, aCell);
        ASSERT_DOUBLES_EQUAL_MESSAGE(pCase, 7.0, fUser0);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, u"ok"_ustr, aUser1);
    }

    // Calling cell address at slot 0 and caller object at slot 1, before visible arguments.
    {
        const char* const pCase = "cell then caller";
        pFuncData->SetCallerPos(1);
        pFuncData->SetCallerCellPos(0);

        m_pDoc->CalcAll();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, sal_Int32(3), xMethod->mnInvokeCount);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, sal_Int32(4), xMethod->maLastArgs.getLength());

        css::table::CellAddress aCell;
        cpo::uno::Reference<css::beans::XPropertySet> xCaller;
        double fUser0 = 0.0;
        OUString aUser1;
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[0] >>= aCell);
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[1] >>= xCaller);
        CPPUNIT_ASSERT_MESSAGE(pCase, xCaller.is());
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[2] >>= fUser0);
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[3] >>= aUser1);
        assertCellAddress(pCase, 0, 3, 3, aCell);
        ASSERT_DOUBLES_EQUAL_MESSAGE(pCase, 7.0, fUser0);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, u"ok"_ustr, aUser1);
    }

    // Both hidden arguments combined with trailing variadic arguments.
    {
        const char* const pCase = "both hidden with varargs";
        ScAddInArgDesc aDescs[2];
        aDescs[0].eType = SC_ADDINARG_STRING;
        aDescs[0].bOptional = false;
        aDescs[1].eType = SC_ADDINARG_VARARGS;
        aDescs[1].bOptional = true;
        pFuncData->SetArguments(2, aDescs);
        pFuncData->SetCallerPos(0);
        pFuncData->SetCallerCellPos(1);

        m_pDoc->SetString(aD4, u"=TESTVOL(\"code\"; 10; \"two\")"_ustr);
        ASSERT_DOUBLES_EQUAL_MESSAGE(pCase, 42.0, m_pDoc->GetValue(aD4));
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, sal_Int32(4), xMethod->mnInvokeCount);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, sal_Int32(4), xMethod->maLastArgs.getLength());

        cpo::uno::Reference<css::beans::XPropertySet> xCaller;
        css::table::CellAddress aCell;
        OUString aCode;
        cpo::uno::Sequence<cpo::uno::Any> aVarArgs;
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[0] >>= xCaller);
        CPPUNIT_ASSERT_MESSAGE(pCase, xCaller.is());
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[1] >>= aCell);
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[2] >>= aCode);
        CPPUNIT_ASSERT_MESSAGE(pCase, xMethod->maLastArgs[3] >>= aVarArgs);
        assertCellAddress(pCase, 0, 3, 3, aCell);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, u"code"_ustr, aCode);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, sal_Int32(2), aVarArgs.getLength());

        double fVar0 = 0.0;
        OUString aVar1;
        CPPUNIT_ASSERT_MESSAGE(pCase, aVarArgs[0] >>= fVar0);
        CPPUNIT_ASSERT_MESSAGE(pCase, aVarArgs[1] >>= aVar1);
        ASSERT_DOUBLES_EQUAL_MESSAGE(pCase, 10.0, fVar0);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, u"two"_ustr, aVar1);
    }
}

// The hidden caller argument should expose the document's properties during the add-in call,
// detach once the call returns, and return empty properties without a document shell.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testCallerSuppliesDocumentProperties)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xDocSupplier(
        m_xDocShell->SfxObjectShell::GetModel(), cpo::uno::UNO_QUERY_THROW);
    xDocSupplier->getDocumentProperties()->getUserDefinedProperties()->addProperty(
        u"TestAddInProp"_ustr, css::beans::PropertyAttribute::REMOVABLE, cpo::uno::Any(true));

    ScopedTestCallerCellAddIn aAddIn;
    ScUnoAddInCollection* pColl = ScGlobal::GetAddInCollection();
    const OUString aVolFuncName
        = TestCallerCellAddIn::SERVICE_NAME + "." + TestCallerCellAddIn::VOL_FUNC_NAME;
    auto* pFuncData = const_cast<ScUnoAddInFuncData*>(pColl->GetFuncData(aVolFuncName, true));
    CPPUNIT_ASSERT(pFuncData);

    rtl::Reference<RecordingIdlMethod> xMethod(new RecordingIdlMethod);
    pFuncData->SetFunction(xMethod, cpo::uno::Any());
    pFuncData->SetArguments(0, nullptr);
    pFuncData->SetCallerPos(0);
    pFuncData->SetCallerCellPos(-1);

    cpo::uno::Reference<css::beans::XPropertySet> xRetainedCaller;
    bool bSawSupplier = false;
    bool bSawProp = false;
    xMethod->maOnInvoke = [&xRetainedCaller, &bSawSupplier,
                           &bSawProp](const cpo::uno::Sequence<cpo::uno::Any>& rArgs) {
        if (rArgs.getLength() != 1 || !(rArgs[0] >>= xRetainedCaller) || !xRetainedCaller.is())
            return;
        const cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xSupplier(
            xRetainedCaller, cpo::uno::UNO_QUERY);
        if (!xSupplier.is())
            return;
        bSawSupplier = true;
        const cpo::uno::Reference<css::document::XDocumentProperties> xProps
            = xSupplier->getDocumentProperties();
        if (!xProps.is())
            return;
        const cpo::uno::Reference<css::beans::XPropertySet> xUser(
            xProps->getUserDefinedProperties(), cpo::uno::UNO_QUERY);
        if (!xUser.is())
            return;
        bool bVal = false;
        if (xUser->getPropertyValue(u"TestAddInProp"_ustr) >>= bVal)
            bSawProp = bVal;
    };

    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTVOL()"_ustr);
    ASSERT_DOUBLES_EQUAL(42.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xMethod->mnInvokeCount);
    CPPUNIT_ASSERT(bSawSupplier);
    CPPUNIT_ASSERT(bSawProp);

    // After the call returns, a retained caller reference should be detached from the document.
    const cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xRetainedSupplier(
        xRetainedCaller, cpo::uno::UNO_QUERY);
    CPPUNIT_ASSERT(xRetainedSupplier.is());
    CPPUNIT_ASSERT(!xRetainedSupplier->getDocumentProperties().is());

    // Calling through ScFunctionAccess (no document shell) should return empty properties.
    bool bNoShellSupplier = false;
    bool bNoShellPropsPresent = true;
    xMethod->maOnInvoke = [&bNoShellSupplier,
                           &bNoShellPropsPresent](const cpo::uno::Sequence<cpo::uno::Any>& rArgs) {
        cpo::uno::Reference<css::beans::XPropertySet> xCaller;
        if (rArgs.getLength() != 1 || !(rArgs[0] >>= xCaller) || !xCaller.is())
            return;
        const cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xSupplier(
            xCaller, cpo::uno::UNO_QUERY);
        if (!xSupplier.is())
            return;
        bNoShellSupplier = true;
        bNoShellPropsPresent = xSupplier->getDocumentProperties().is();
    };
    rtl::Reference<ScFunctionAccess> xFuncAccess(new ScFunctionAccess);
    const cpo::uno::Any aFuncResult = xFuncAccess->callFunction(u"TESTVOL"_ustr, {});
    double fFuncResult = 0.0;
    CPPUNIT_ASSERT(aFuncResult >>= fFuncResult);
    ASSERT_DOUBLES_EQUAL(42.0, fFuncResult);
    CPPUNIT_ASSERT(bNoShellSupplier);
    CPPUNIT_ASSERT(!bNoShellPropsPresent);

    xMethod->maOnInvoke = {};
}

// Hard recalc volatile notification

// Hard recalculation should notify volatile add-in results with the sheet index
// or -1 for the whole document, while soft recalculation should not.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testHardRecalcNotifiesVolatileResults)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    m_pDoc->InsertTab(1, u"Sheet2"_ustr);

    ScopedTestCallerCellAddIn aAddIn;
    rtl::Reference<TestVolatileResult> xVol1(new TestVolatileResult(cpo::uno::Any(10.0)));
    rtl::Reference<TestVolatileResult> xVol2(new TestVolatileResult(cpo::uno::Any(20.0)));
    aAddIn.get().setVolatileResult(u"k1"_ustr, xVol1);
    aAddIn.get().setVolatileResult(u"k2"_ustr, xVol2);

    const ScAddress aSheet1A1(0, 0, 0);
    const ScAddress aSheet2A1(0, 0, 1);
    m_pDoc->SetString(aSheet1A1, u"=TESTVOL(\"k1\")"_ustr);
    m_pDoc->SetString(aSheet2A1, u"=TESTVOL(\"k2\")"_ustr);
    ASSERT_DOUBLES_EQUAL(10.0, m_pDoc->GetValue(aSheet1A1));
    ASSERT_DOUBLES_EQUAL(20.0, m_pDoc->GetValue(aSheet2A1));

    // A document recalculation outside the hard-recalc commands, and a soft recalculation,
    // should not notify volatile results.
    m_pDoc->CalcAll();
    m_xDocShell->DoRecalc(false);
    CPPUNIT_ASSERT_EQUAL(size_t(0), xVol1->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL(size_t(0), xVol2->getHardRecalcSheets().size());

    // Hard-recalculating Sheet2 should notify all volatile results with sheet index 1.
    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalcSheet(1).has_value());
    CPPUNIT_ASSERT_EQUAL(size_t(1), xVol1->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL(size_t(1), xVol2->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL(sal_Int16(1), xVol1->getHardRecalcSheets()[0]);
    CPPUNIT_ASSERT_EQUAL(sal_Int16(1), xVol2->getHardRecalcSheets()[0]);

    // Hard-recalculating the whole document should notify all volatile results with -1.
    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalc().has_value());
    CPPUNIT_ASSERT_EQUAL(size_t(2), xVol1->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL(size_t(2), xVol2->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL(sal_Int16(-1), xVol1->getHardRecalcSheets()[1]);
    CPPUNIT_ASSERT_EQUAL(sal_Int16(-1), xVol2->getHardRecalcSheets()[1]);
}

// Hard-recalc notification should fire before cells recalculate. The add-in
// call count should stay unchanged at notification time and increase by one after.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testHardRecalcNotifiesBeforeRecalcRuns)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    ScopedTestCallerCellAddIn aAddIn;
    rtl::Reference<TestVolatileResult> xVol(new TestVolatileResult(cpo::uno::Any(10.0)));
    aAddIn.get().setVolatileResult(u"k1"_ustr, xVol);

    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTVOL(\"k1\")"_ustr);
    ASSERT_DOUBLES_EQUAL(10.0, m_pDoc->GetValue(aA1));

    const TestCallerCellAddIn* pAddIn = &aAddIn.get();
    sal_Int32 nCallsAtNotify = -1;
    xVol->setOnHardRecalc([pAddIn, &nCallsAtNotify](sal_Int16) {
        nCallsAtNotify = pAddIn->getCallCount();
    });

    const sal_Int32 nCallsBefore = aAddIn.get().getCallCount();
    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalc().has_value());
    CPPUNIT_ASSERT_EQUAL(nCallsBefore, nCallsAtNotify);
    CPPUNIT_ASSERT_EQUAL(nCallsBefore + 1, aAddIn.get().getCallCount());

    // Repeat for a single-sheet hard recalculation.
    nCallsAtNotify = -1;
    const sal_Int32 nCallsBeforeSheet = aAddIn.get().getCallCount();
    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalcSheet(0).has_value());
    CPPUNIT_ASSERT_EQUAL(nCallsBeforeSheet, nCallsAtNotify);
    CPPUNIT_ASSERT_EQUAL(nCallsBeforeSheet + 1, aAddIn.get().getCallCount());

    // A formula with a forced recalculation mode reads A1. It should still see the
    // notification before A1 calls the add-in again.
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA2, u"==A1"_ustr);
    nCallsAtNotify = -1;
    const sal_Int32 nCallsBeforeForced = aAddIn.get().getCallCount();
    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalcSheet(0).has_value());
    CPPUNIT_ASSERT_EQUAL(nCallsBeforeForced, nCallsAtNotify);
    CPPUNIT_ASSERT_EQUAL(nCallsBeforeForced + 1, aAddIn.get().getCallCount());
    xVol->setOnHardRecalc({});
}

// Hard recalculation should notify only the volatile results registered on the
// recalculated document.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testHardRecalcScopedToDocument)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    ScopedTestCallerCellAddIn aAddIn;

    ScDocShellRef xOtherDocSh = new ScDocShell(SfxModelFlags::EMBEDDED_OBJECT
                                               | SfxModelFlags::DISABLE_EMBEDDED_SCRIPTS
                                               | SfxModelFlags::DISABLE_DOCUMENT_RECOVERY);
    xOtherDocSh->DoInitUnitTest();
    ScDocument& rOtherDoc = xOtherDocSh->GetDocument();
    sc::AutoCalcSwitch aOtherACSwitch(rOtherDoc, true);
    rOtherDoc.InsertTab(0, u"Sheet1"_ustr);

    rtl::Reference<TestVolatileResult> xVolDoc1(new TestVolatileResult(cpo::uno::Any(1.0)));
    rtl::Reference<TestVolatileResult> xVolDoc2(new TestVolatileResult(cpo::uno::Any(2.0)));
    aAddIn.get().setVolatileResult(u"doc1"_ustr, xVolDoc1);
    aAddIn.get().setVolatileResult(u"doc2"_ustr, xVolDoc2);

    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTVOL(\"doc1\")"_ustr);
    rOtherDoc.SetString(aA1, u"=TESTVOL(\"doc2\")"_ustr);
    ASSERT_DOUBLES_EQUAL(1.0, m_pDoc->GetValue(aA1));
    ASSERT_DOUBLES_EQUAL(2.0, rOtherDoc.GetValue(aA1));

    // Hard-recalculating the first document should notify only its volatile result.
    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalc().has_value());
    CPPUNIT_ASSERT_EQUAL(size_t(1), xVolDoc1->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL(sal_Int16(-1), xVolDoc1->getHardRecalcSheets()[0]);
    CPPUNIT_ASSERT_EQUAL(size_t(0), xVolDoc2->getHardRecalcSheets().size());

    // Hard-recalculating a sheet on the second document should notify only its volatile result.
    CPPUNIT_ASSERT(xOtherDocSh->DoHardRecalcSheet(0).has_value());
    CPPUNIT_ASSERT_EQUAL(size_t(1), xVolDoc1->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL(size_t(1), xVolDoc2->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL(sal_Int16(0), xVolDoc2->getHardRecalcSheets()[0]);

    xOtherDocSh->DoClose();
    xOtherDocSh.clear();
}

// Error cases: caller cell sentinel contexts

// Evaluating an add-in outside a sheet formula cell should pass the (-1, -1, -1)
// sentinel address.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testCallerCellSentinelForNonCellEvaluation)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    ScopedTestCallerCellAddIn aAddIn;

    // Calling an add-in directly without a sheet cell has no cell position.
    // A boolean add-in result reads as 0, so only a numeric result is checked.
    {
        const char* const pCase = "function access";
        rtl::Reference<ScFunctionAccess> xAccess(new ScFunctionAccess());
        const cpo::uno::Any aFuncRes = xAccess->callFunction(u"TESTCELLPOS"_ustr, {});
        double fFuncRes = 0.0;
        CPPUNIT_ASSERT_MESSAGE(pCase, aFuncRes >>= fFuncRes);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, size_t(1), aAddIn.get().getCellPosHistory().size());
        assertCellAddress(pCase, -1, -1, -1, aAddIn.get().getCellPosHistory().back());
    }

    // Standalone formula evaluation (Function Wizard or validation) on an empty cell.
    const ScAddress aA1(0, 0, 0);
    {
        const char* const pCase = "standalone empty cell";
        ScSimpleFormulaCalculator aCalc(*m_pDoc, aA1, u"=TESTCELLPOS()"_ustr, false);
        aCalc.Calculate();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, FormulaError::NONE, aCalc.GetErrCode());
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, size_t(2), aAddIn.get().getCellPosHistory().size());
        assertCellAddress(pCase, -1, -1, -1, aAddIn.get().getCellPosHistory().back());
    }

    // Standalone formula evaluation over a cell that already holds another formula. Because
    // the evaluated formula is not the cell's own, it should still get the sentinel.
    const ScAddress aB3(1, 2, 0);
    m_pDoc->SetString(aB3, u"=1+1"_ustr);
    {
        const char* const pCase = "standalone over formula cell";
        ScSimpleFormulaCalculator aCalc(*m_pDoc, aB3, u"=TESTCELLPOS()"_ustr, false);
        aCalc.Calculate();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, FormulaError::NONE, aCalc.GetErrCode());
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, size_t(3), aAddIn.get().getCellPosHistory().size());
        assertCellAddress(pCase, -1, -1, -1, aAddIn.get().getCellPosHistory().back());
    }

    // A formula evaluated outside the sheet, like a conditional format formula.
    {
        const char* const pCase = "outside sheet formula";
        auto pDetached = std::make_unique<ScFormulaCell>(*m_pDoc, aB3, u"=TESTCELLPOS()"_ustr);
        pDetached->Interpret();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pCase, size_t(4), aAddIn.get().getCellPosHistory().size());
        assertCellAddress(pCase, -1, -1, -1, aAddIn.get().getCellPosHistory().back());
    }
}

// An add-in called inside LET or LAMBDA in a cell should receive the (-1, -1, -1) sentinel.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testCallerCellSentinelForLetAndLambda)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    ScopedTestCallerCellAddIn aAddIn;

    const ScAddress aB2(1, 1, 0);
    m_pDoc->SetString(aB2, u"=LET(x; 1; TESTCELLPOS())"_ustr);
    CPPUNIT_ASSERT_EQUAL_MESSAGE("LET", FormulaError::NONE, m_pDoc->GetErrCode(aB2));
    CPPUNIT_ASSERT_EQUAL_MESSAGE("LET", size_t(1), aAddIn.get().getCellPosHistory().size());
    assertCellAddress("LET", -1, -1, -1, aAddIn.get().getCellPosHistory().back());

    const ScAddress aC4(2, 3, 0);
    m_pDoc->SetString(aC4, u"=LAMBDA(x; TESTCELLPOS())(1)"_ustr);
    CPPUNIT_ASSERT_EQUAL_MESSAGE("LAMBDA", FormulaError::NONE, m_pDoc->GetErrCode(aC4));
    CPPUNIT_ASSERT_EQUAL_MESSAGE("LAMBDA", size_t(2), aAddIn.get().getCellPosHistory().size());
    assertCellAddress("LAMBDA", -1, -1, -1, aAddIn.get().getCellPosHistory().back());
}

// Error cases: hard recalc edge conditions

// Hard recalculation should skip volatile results without hard-recalc support
// and isolate throwing callbacks so remaining listeners still run.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc,
                     testHardRecalcSkipsPlainVolatileAndCatchesExceptions)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    ScopedTestCallerCellAddIn aAddIn;
    rtl::Reference<PlainVolatileResult> xPlain(new PlainVolatileResult(cpo::uno::Any(5.0)));
    rtl::Reference<TestVolatileResult> xThrowing(new TestVolatileResult(cpo::uno::Any(6.0)));
    rtl::Reference<TestVolatileResult> xGood(new TestVolatileResult(cpo::uno::Any(7.0)));
    xThrowing->setOnHardRecalc(
        [](sal_Int16) { throw cpo::uno::RuntimeException(u"hard recalc failure"_ustr); });

    aAddIn.get().setVolatileResult(u"plain"_ustr, xPlain);
    aAddIn.get().setVolatileResult(u"throwing"_ustr, xThrowing);
    aAddIn.get().setVolatileResult(u"good"_ustr, xGood);

    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    const ScAddress aA3(0, 2, 0);
    m_pDoc->SetString(aA1, u"=TESTVOL(\"plain\")"_ustr);
    m_pDoc->SetString(aA2, u"=TESTVOL(\"throwing\")"_ustr);
    m_pDoc->SetString(aA3, u"=TESTVOL(\"good\")"_ustr);
    ASSERT_DOUBLES_EQUAL(5.0, m_pDoc->GetValue(aA1));
    ASSERT_DOUBLES_EQUAL(6.0, m_pDoc->GetValue(aA2));
    ASSERT_DOUBLES_EQUAL(7.0, m_pDoc->GetValue(aA3));

    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalc().has_value());
    CPPUNIT_ASSERT_EQUAL_MESSAGE("throwing callback", size_t(1),
                                 xThrowing->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL_MESSAGE("remaining listener", size_t(1),
                                 xGood->getHardRecalcSheets().size());
    CPPUNIT_ASSERT_EQUAL_MESSAGE("remaining listener sheet", sal_Int16(-1),
                                 xGood->getHardRecalcSheets()[0]);
}

// Single-sheet hard recalculation with an out-of-range sheet index should fail
// without notifying volatile results.
CPPUNIT_TEST_FIXTURE(TestAddInCallerCellRecalc, testHardRecalcIgnoresOutOfRangeSheet)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    ScopedTestCallerCellAddIn aAddIn;
    rtl::Reference<TestVolatileResult> xVol(new TestVolatileResult(cpo::uno::Any(7.0)));
    aAddIn.get().setVolatileResult(u"k1"_ustr, xVol);

    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTVOL(\"k1\")"_ustr);
    ASSERT_DOUBLES_EQUAL(7.0, m_pDoc->GetValue(aA1));

    CPPUNIT_ASSERT_MESSAGE("negative sheet index",
                           !m_xDocShell->DoHardRecalcSheet(-1).has_value());
    CPPUNIT_ASSERT_MESSAGE("sheet index past end",
                           !m_xDocShell->DoHardRecalcSheet(99).has_value());
    CPPUNIT_ASSERT_EQUAL(size_t(0), xVol->getHardRecalcSheets().size());
}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
