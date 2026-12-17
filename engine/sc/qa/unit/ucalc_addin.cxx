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
#include "helper/testaddin.hxx"

#include <addincol.hxx>
#include <attrib.hxx>
#include <clipparam.hxx>
#include <compiler.hxx>
#include <docfunc.hxx>
#include <formulacell.hxx>
#include <global.hxx>
#include <markdata.hxx>
#include <parclass.hxx>
#include <rangenam.hxx>
#include <rangeseq.hxx>
#include <scmatrix.hxx>
#include <scopetools.hxx>
#include <tabprotection.hxx>
#include <token.hxx>
#include <tokenarray.hxx>
#include <undomanager.hxx>

#include <com/sun/star/lang/XMultiServiceFactory.hpp>
#include <com/sun/star/lang/XServiceInfo.hpp>
#include <com/sun/star/sheet/FormulaLanguage.hpp>
#include <com/sun/star/sheet/ResultEvent.hpp>
#include <com/sun/star/sheet/XVolatileResult.hpp>
#include <comphelper/processfactory.hxx>
#include <cppuhelper/implbase.hxx>
#include <cppuhelper/supportsservice.hxx>
#include <cppuhelper/weak.hxx>
#include <cpo/uno/Any.hxx>
#include <cpo/uno/Sequence.hxx>
#include <formula/FormulaCompiler.hxx>
#include <formula/errorcodes.hxx>
#include <formula/paramclass.hxx>
#include <formula/token.hxx>
#include <org/collaboraoffice/sheet/AddInFunctionCapability.hpp>
#include <org/collaboraoffice/sheet/VolatileResultDetail.hpp>
#include <tools/color.hxx>
#include <vcl/bitmap.hxx>
#include <vcl/graph.hxx>

#include <iterator>
#include <limits>
#include <memory>
#include <utility>

using namespace org::collaboraoffice::sheet;

namespace
{
ScFormulaCell* insertEligibleFormula(ScDocument& rDoc, const ScAddress& rPos,
                                     const OUString& rFormula)
{
    ScCompiler aComp(rDoc, rPos, rDoc.GetGrammar(), false, false);
    std::unique_ptr<ScTokenArray> pCode = aComp.CompileString(rFormula);
    auto pCell = new ScFormulaCell(rDoc, rPos, std::move(pCode));
    pCell->SetAutoDynamicArrayEligible(true);
    rDoc.SetFormulaCell(rPos, pCell);
    return pCell;
}

// Add-in implementing XAddIn and one function, without XAddInFunctionCapabilities.
class PlainAddIn final
    : public cppu::WeakImplHelper<css::sheet::XAddIn, css::lang::XServiceName,
                                  css::sheet::XFunctionAccess>
{
public:
    static constexpr OUString SERVICE_NAME = u"sc.qa.PlainTestAddIn"_ustr;
    static constexpr OUString FUNC_NAME = u"callFunction"_ustr;

    // XAddIn
    OUString getProgrammaticFuntionName(const OUString& rDisplayName) override
    {
        return rDisplayName == "PLAINFN" ? FUNC_NAME : rDisplayName;
    }
    OUString getDisplayFunctionName(const OUString& rProgrammaticName) override
    {
        return rProgrammaticName == FUNC_NAME ? u"PLAINFN"_ustr : rProgrammaticName;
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

    // XFunctionAccess
    cpo::uno::Any callFunction(const OUString&,
                               const cpo::uno::Sequence<cpo::uno::Any>&) override
    {
        return cpo::uno::Any(0.0);
    }
};

class PlainAddInFactory final
    : public cppu::WeakImplHelper<css::lang::XSingleComponentFactory, css::lang::XServiceInfo>
{
public:
    explicit PlainAddInFactory(rtl::Reference<PlainAddIn> xAddIn)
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
    OUString getImplementationName() override { return PlainAddIn::SERVICE_NAME; }
    bool supportsService(const OUString& rServiceName) override
    {
        return cppu::supportsService(this, rServiceName);
    }
    cpo::uno::Sequence<OUString> getSupportedServiceNames() override
    {
        return { u"com.sun.star.sheet.AddIn"_ustr, PlainAddIn::SERVICE_NAME };
    }

private:
    rtl::Reference<PlainAddIn> mxAddIn;
};

class ScopedPlainAddIn final
{
public:
    ScopedPlainAddIn()
        : mxServiceManager(comphelper::getProcessServiceFactory(), cpo::uno::UNO_QUERY_THROW)
        , mxFactory(new PlainAddInFactory(new PlainAddIn))
    {
        mxServiceManager->insert(cpo::uno::Any(mxFactory));
        ScGlobal::GetAddInCollection()->Clear();
    }

    ~ScopedPlainAddIn()
    {
        mxServiceManager->remove(cpo::uno::Any(mxFactory));
        ScGlobal::GetAddInCollection()->Clear();
    }

    ScopedPlainAddIn(const ScopedPlainAddIn&) = delete;
    ScopedPlainAddIn& operator=(const ScopedPlainAddIn&) = delete;

private:
    cpo::uno::Reference<css::container::XSet> mxServiceManager;
    cpo::uno::Reference<css::lang::XSingleComponentFactory> mxFactory;
};

// Plain volatile result without claim or detail interfaces.
class PlainVolatileResult final : public cppu::WeakImplHelper<css::sheet::XVolatileResult>
{
public:
    explicit PlainVolatileResult(cpo::uno::Any aValue)
        : maValue(std::move(aValue))
    {
    }

    void addResultListener(
        const cpo::uno::Reference<css::sheet::XResultListener>& rListener) override
    {
        if (!rListener.is())
            return;
        css::sheet::ResultEvent aEvent;
        aEvent.Source = cppu::getXWeak(this);
        aEvent.Value = maValue;
        rListener->modified(aEvent);
    }

    void removeResultListener(const cpo::uno::Reference<css::sheet::XResultListener>&) override {}

private:
    cpo::uno::Any maValue;
};
}

class TestAddInCapabilities : public ScUcalcTestBase
{
};

class TestAddInVolatileResult : public ScUcalcTestBase
{
};

// Capabilities

// Declared add-in capabilities should be read per function, the capability query itself should
// not appear as a spreadsheet function, and an add-in without it should default to none.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testAddInCapabilitiesRead)
{
    ScUnoAddInCollection* pColl = ScGlobal::GetAddInCollection();

    {
        ScopedTestAddIn aAddIn(AddInFunctionCapability::ERRORS_AS_TEXT, 0);

        const ScUnoAddInFuncData* pCallData
            = pColl->GetFuncData(TestAddIn::SERVICE_NAME + "." + TestAddIn::CALL_FUNC_NAME, true);
        CPPUNIT_ASSERT(pCallData);
        CPPUNIT_ASSERT(pCallData->HasCapability(AddInFunctionCapability::ERRORS_AS_TEXT));
        CPPUNIT_ASSERT(!pCallData->HasCapability(AddInFunctionCapability::ARRAY_RESULT));
        CPPUNIT_ASSERT(!pCallData->HasCapability(AddInFunctionCapability::REFERENCE_VARARGS));

        const ScUnoAddInFuncData* pArrayData
            = pColl->GetFuncData(TestAddIn::SERVICE_NAME + "." + TestAddIn::ARRAY_FUNC_NAME, true);
        CPPUNIT_ASSERT(pArrayData);
        CPPUNIT_ASSERT(!pArrayData->HasCapability(AddInFunctionCapability::ERRORS_AS_TEXT));
        CPPUNIT_ASSERT(!pArrayData->HasCapability(AddInFunctionCapability::ARRAY_RESULT));
        CPPUNIT_ASSERT(!pArrayData->HasCapability(AddInFunctionCapability::REFERENCE_VARARGS));

        // The capability query method is internal and not exposed as a spreadsheet function.
        CPPUNIT_ASSERT(
            !pColl->GetFuncData(TestAddIn::SERVICE_NAME + ".getFunctionCapabilities", false));
    }

    // An add-in that does not declare capabilities has none set.
    {
        ScopedPlainAddIn aPlainAddIn;
        const ScUnoAddInFuncData* pPlainData
            = pColl->GetFuncData(PlainAddIn::SERVICE_NAME + "." + PlainAddIn::FUNC_NAME, true);
        CPPUNIT_ASSERT(pPlainData);
        CPPUNIT_ASSERT(!pPlainData->HasCapability(AddInFunctionCapability::ERRORS_AS_TEXT));
        CPPUNIT_ASSERT(!pPlainData->HasCapability(AddInFunctionCapability::ARRAY_RESULT));
        CPPUNIT_ASSERT(!pPlainData->HasCapability(AddInFunctionCapability::REFERENCE_VARARGS));
    }
}

// A range or matrix argument containing an error cell should reach a function that takes errors
// as text as the English error name, and fail the call without that capability.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testAddInErrorsAsTextRangeArgument)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    // A1 holds 10 and A2 holds #DIV/0!.
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetValue(aA1, 10.0);
    m_pDoc->SetString(aA2, u"=1/0"_ustr);

    const OUString aDivZero
        = formula::FormulaCompiler()
              .GetOpCodeMap(css::sheet::FormulaLanguage::ENGLISH)
              ->getSymbol(ocErrDivZero);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);

    {
        ScopedTestAddIn aAddIn(AddInFunctionCapability::ERRORS_AS_TEXT, 0);

        struct Row
        {
            const char* pName;
            bool bMatrix;
            OUString aFormula;
            SCROW nRow;
        };
        const Row aRows[] = {
            { "svDoubleRef", false, u"=TESTFN(\"range\";A1:A2)"_ustr, 0 },
            { "svMatrix", true, u"=TESTFN(\"matrix\";A1:A2+0)"_ustr, 1 },
        };

        sal_Int32 nExpectedCalls = 0;
        for (const Row& rRow : aRows)
        {
            const ScAddress aPos(2, rRow.nRow, 0);
            if (rRow.bMatrix)
                m_pDoc->InsertMatrixFormula(aPos.Col(), aPos.Row(), aPos.Col(), aPos.Row(), aMark,
                                            rRow.aFormula);
            else
                m_pDoc->SetString(aPos, rRow.aFormula);

            ++nExpectedCalls;
            CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, FormulaError::NONE, m_pDoc->GetErrCode(aPos));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, 42.0, m_pDoc->GetValue(aPos));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, nExpectedCalls, aAddIn.get().getCallCount());

            const cpo::uno::Sequence<cpo::uno::Any>& rArgs = aAddIn.get().getLastCallArguments();
            CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, sal_Int32(1), rArgs.getLength());
            cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
            CPPUNIT_ASSERT_MESSAGE(rRow.pName, rArgs[0] >>= aGrid);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, sal_Int32(2), aGrid.getLength());
            CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, sal_Int32(1), aGrid[0].getLength());
            CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, sal_Int32(1), aGrid[1].getLength());

            double fFirst = 0.0;
            CPPUNIT_ASSERT_MESSAGE(rRow.pName, aGrid[0][0] >>= fFirst);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, 10.0, fFirst);
            OUString aSecond;
            CPPUNIT_ASSERT_MESSAGE(rRow.pName, aGrid[1][0] >>= aSecond);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, aDivZero, aSecond);
        }
    }

    // Without ERRORS_AS_TEXT, an error cell in a range or matrix argument fails the call.
    {
        ScopedTestAddIn aAddIn(0, 0);

        const ScAddress aD1(3, 0, 0);
        m_pDoc->SetString(aD1, u"=TESTFN(\"range\";A1:A2)"_ustr);
        CPPUNIT_ASSERT_EQUAL_MESSAGE("range argument", FormulaError::IllegalParameter,
                                     m_pDoc->GetErrCode(aD1));
        CPPUNIT_ASSERT_EQUAL_MESSAGE("range argument", sal_Int32(0), aAddIn.get().getCallCount());

        const ScAddress aD2(3, 1, 0);
        m_pDoc->InsertMatrixFormula(aD2.Col(), aD2.Row(), aD2.Col(), aD2.Row(), aMark,
                                    u"=TESTFN(\"matrix\";A1:A2+0)"_ustr);
        CPPUNIT_ASSERT_EQUAL_MESSAGE("matrix argument", FormulaError::DivisionByZero,
                                     m_pDoc->GetErrCode(aD2));
        CPPUNIT_ASSERT_EQUAL_MESSAGE("matrix argument", sal_Int32(0), aAddIn.get().getCallCount());
    }

    m_pDoc->DeleteTab(0);
}

// A freshly typed formula over an array-result add-in should become a dynamic array, and stay
// a plain cell without that capability.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testAddInArrayResultPromotesDynamicArray)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    {
        ScopedTestAddIn aAddIn(0, AddInFunctionCapability::ARRAY_RESULT);

        const ScAddress aA1(0, 0, 0);
        ScFormulaCell* pA1 = insertEligibleFormula(*m_pDoc, aA1, u"=TESTARRAY()"_ustr);
        m_pDoc->CalcAll();

        CPPUNIT_ASSERT(pA1->IsDynamicArrayMaster());
        CPPUNIT_ASSERT_EQUAL(ScMatrixMode::Formula, pA1->GetMatrixFlag());
        SCCOL nCols = 0;
        SCROW nRows = 0;
        pA1->GetMatColsRows(nCols, nRows);
        CPPUNIT_ASSERT_EQUAL(static_cast<SCCOL>(1), nCols);
        CPPUNIT_ASSERT_EQUAL(static_cast<SCROW>(1), nRows);
        CPPUNIT_ASSERT_EQUAL(7.0, m_pDoc->GetValue(aA1));
    }

    // Without ARRAY_RESULT, the formula stays a plain single cell.
    {
        ScopedTestAddIn aAddIn(0, 0);

        const ScAddress aB1(1, 0, 0);
        ScFormulaCell* pB1 = insertEligibleFormula(*m_pDoc, aB1, u"=TESTARRAY()"_ustr);
        m_pDoc->CalcAll();

        CPPUNIT_ASSERT(!pB1->IsDynamicArrayMaster());
        CPPUNIT_ASSERT_EQUAL(ScMatrixMode::NONE, pB1->GetMatrixFlag());
    }

    m_pDoc->DeleteTab(0);
}

// An imported formula naming an array-result add-in in upper case should still receive the
// implicit-intersection operator.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testAddInArrayResultImplicitIntersectionUpperCaseName)
{
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    ScopedTestAddIn aAddIn(0, AddInFunctionCapability::ARRAY_RESULT);

    ScTokenArray aCode(*m_pDoc);
    aCode.AddExternal(
        OUString(TestAddIn::SERVICE_NAME + "." + TestAddIn::ARRAY_FUNC_NAME).toAsciiUpperCase());
    aCode.AddOpCode(ocOpen);
    aCode.AddOpCode(ocClose);

    const ScAddress aA1(0, 0, 0);
    ScFormulaCell::ResolveImplicitIntersection(aCode, *m_pDoc, aA1);

    CPPUNIT_ASSERT(aCode.GetLen() > 0);
    CPPUNIT_ASSERT_EQUAL(ocSingleValue, aCode.GetArray()[0]->GetOpCode());

    m_pDoc->DeleteTab(0);
}

// Extra range arguments to a varargs add-in should pass as ranges in one call with
// REFERENCE_VARARGS, and iterate elementwise without it.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testAddInReferenceVarArgs)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    // A1:A2 and B1:B2 hold two 2x1 ranges passed to TESTFN.
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    const ScAddress aB1(1, 0, 0);
    const ScAddress aB2(1, 1, 0);
    m_pDoc->SetValue(aA1, 1.0);
    m_pDoc->SetValue(aA2, 2.0);
    m_pDoc->SetValue(aB1, 3.0);
    m_pDoc->SetValue(aB2, 4.0);

    const formula::FormulaExternalToken aTok(
        ocExternal, TestAddIn::SERVICE_NAME + "." + TestAddIn::CALL_FUNC_NAME);
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);

    {
        ScopedTestAddIn aAddIn(AddInFunctionCapability::REFERENCE_VARARGS, 0);

        CPPUNIT_ASSERT_EQUAL(formula::Value,
                             ScParameterClassification::GetParameterType(&aTok, 0));
        CPPUNIT_ASSERT_EQUAL(formula::Reference,
                             ScParameterClassification::GetParameterType(&aTok, 1));
        CPPUNIT_ASSERT_EQUAL(formula::Reference,
                             ScParameterClassification::GetParameterType(&aTok, 2));

        const ScAddress aC1(2, 0, 0);
        m_pDoc->InsertMatrixFormula(aC1.Col(), aC1.Row(), aC1.Col(), aC1.Row(), aMark,
                                    u"=TESTFN(\"refs\";A1:A2;B1:B2)"_ustr);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aC1));
        CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aAddIn.get().getCallCount());

        const cpo::uno::Sequence<cpo::uno::Any>& rArgs = aAddIn.get().getLastCallArguments();
        CPPUNIT_ASSERT_EQUAL(sal_Int32(2), rArgs.getLength());
        cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aSecondRange;
        CPPUNIT_ASSERT(rArgs[1] >>= aSecondRange);
        CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aSecondRange.getLength());
    }

    // Without REFERENCE_VARARGS, an extra range argument is iterated elementwise.
    {
        ScopedTestAddIn aAddIn(0, 0);

        CPPUNIT_ASSERT_EQUAL(formula::Value,
                             ScParameterClassification::GetParameterType(&aTok, 2));

        const ScAddress aD1(3, 0, 0);
        m_pDoc->InsertMatrixFormula(aD1.Col(), aD1.Row(), aD1.Col(), aD1.Row(), aMark,
                                    u"=TESTFN(\"refs\";A1:A2;B1:B2)"_ustr);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aD1));
        CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aAddIn.get().getCallCount());
    }

    m_pDoc->DeleteTab(0);
}

// Each data error in a matrix argument should convert to its fixed English error name, falling
// back to Err:<n> for an unnamed error.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testMatrixToSequenceErrorNames)
{
    struct Row
    {
        const char* pName;
        FormulaError eErr;
        OUString aExpected;
    };
    const Row aRows[] = {
        { "DivisionByZero", FormulaError::DivisionByZero, u"#DIV/0!"_ustr },
        { "NoValue", FormulaError::NoValue, u"#VALUE!"_ustr },
        { "NoRef", FormulaError::NoRef, u"#REF!"_ustr },
        { "IllegalFPOperation", FormulaError::IllegalFPOperation, u"#NUM!"_ustr },
        { "NotAvailable", FormulaError::NotAvailable, u"#N/A"_ustr },
        { "NoName", FormulaError::NoName, u"#NAME?"_ustr },
        { "NoCode", FormulaError::NoCode, u"#NULL!"_ustr },
        { "Spill", FormulaError::Spill, u"#SPILL!"_ustr },
        { "Calculation", FormulaError::Calculation, u"#CALC!"_ustr },
        { "Blocked", FormulaError::Blocked, u"#BLOCKED!"_ustr },
        { "IllegalArgument", FormulaError::IllegalArgument, u"Err:502"_ustr },
    };

    ScMatrixRef pMatrix = new ScMatrix(1, 1);
    cpo::uno::Any aAny;
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
    OUString aText;
    for (const Row& rRow : aRows)
    {
        pMatrix->PutError(rRow.eErr, 0, 0);
        CPPUNIT_ASSERT_MESSAGE(rRow.pName,
                               ScRangeToSequence::FillMixedArray(aAny, pMatrix.get(),
                                                                 /*bDataTypes=*/false,
                                                                 /*bErrorsAsText=*/true));
        CPPUNIT_ASSERT_MESSAGE(rRow.pName, aAny >>= aGrid);
        CPPUNIT_ASSERT_MESSAGE(rRow.pName, aGrid[0][0] >>= aText);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, rRow.aExpected, aText);
    }
}

// Non-finite numbers in a matrix argument should convert to #NUM! alongside a regular error name.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testMatrixToSequenceNonFiniteIsErrorText)
{
    struct Row
    {
        const char* pName;
        double fVal;
        OUString aExpected;
    };
    const Row aNonFinite[] = {
        { "quiet NaN", std::numeric_limits<double>::quiet_NaN(), u"#NUM!"_ustr },
        { "+inf", std::numeric_limits<double>::infinity(), u"#NUM!"_ustr },
        { "-inf", -std::numeric_limits<double>::infinity(), u"#NUM!"_ustr },
    };

    ScMatrixRef pMatrix = new ScMatrix(4, 1);
    pMatrix->PutError(FormulaError::DivisionByZero, 0, 0);
    for (SCSIZE nC = 0; nC < std::size(aNonFinite); ++nC)
        pMatrix->PutDouble(aNonFinite[nC].fVal, nC + 1, 0);

    cpo::uno::Any aAny;
    CPPUNIT_ASSERT(ScRangeToSequence::FillMixedArray(aAny, pMatrix.get(), /*bDataTypes=*/false,
                                                     /*bErrorsAsText=*/true));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
    CPPUNIT_ASSERT(aAny >>= aGrid);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(4), aGrid[0].getLength());

    OUString aText;
    CPPUNIT_ASSERT(aGrid[0][0] >>= aText);
    CPPUNIT_ASSERT_EQUAL(u"#DIV/0!"_ustr, aText);
    for (SCSIZE nC = 0; nC < std::size(aNonFinite); ++nC)
    {
        CPPUNIT_ASSERT_MESSAGE(aNonFinite[nC].pName, aGrid[0][nC + 1] >>= aText);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(aNonFinite[nC].pName, aNonFinite[nC].aExpected, aText);
    }
}

// Volatile results: claim, pending, details, and cell queries

// A claimed volatile result should rerun on recalculation, claim once per result per evaluation,
// defer claims while a multi-call cell is still settling, and skip claiming inside a LAMBDA body.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testVolatileResultClaimReruns)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    ScopedTestAddIn aAddIn;

    // First evaluation claims once without rerunning. A later recalculation reruns once claimed.
    rtl::Reference<TestVolatileResult> xSingle = new TestVolatileResult(cpo::uno::Any(10.0));
    aAddIn.get().setVolatileResult(u"single"_ustr, xSingle);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTFN(\"single\")"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(10.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aAddIn.get().getCallCount());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xSingle->getClaimCount());
    CPPUNIT_ASSERT_EQUAL(std::size_t(1), xSingle->getClaimedCells().size());
    CPPUNIT_ASSERT_EQUAL(sal_Int16(0), xSingle->getClaimedCells()[0].Sheet);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), xSingle->getClaimedCells()[0].Column);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), xSingle->getClaimedCells()[0].Row);

    xSingle->setClaimAnswer(true);
    m_pDoc->GetFormulaCell(aA1)->SetDirty();
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aAddIn.get().getCallCount()); // +2 calls on rerun
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xSingle->getClaimCount());

    // A two-call cell should not rerun while still settling from a Busy result.
    rtl::Reference<TestVolatileResult> xFirst = new TestVolatileResult();
    rtl::Reference<TestVolatileResult> xSecond = new TestVolatileResult();
    aAddIn.get().setVolatileResult(u"a"_ustr, xFirst);
    aAddIn.get().setVolatileResult(u"b"_ustr, xSecond);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetString(aB1, u"=TESTFN(\"a\")+TESTFN(\"b\")"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    // First call returns Busy and stops evaluation before the second call runs.
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(4), aAddIn.get().getCallCount());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xFirst->getClaimCount());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), xSecond->getClaimCount());

    // First call finishes while the second stays Busy. Settling skips reruns and defers claims.
    xFirst->setClaimAnswer(true);
    xSecond->setClaimAnswer(true);
    xFirst->finish(cpo::uno::Any(10.0));
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(6), aAddIn.get().getCallCount()); // 1 each, no rerun
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xFirst->getClaimCount());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), xSecond->getClaimCount());

    // Second call finishes. Settling runs each call once and records both claims at the end.
    xSecond->finish(cpo::uno::Any(20.0));
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(30.0, m_pDoc->GetValue(aB1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(8), aAddIn.get().getCallCount()); // 1 each, no rerun
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xFirst->getClaimCount());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xSecond->getClaimCount());

    // The cell is settled now. Recalculating reruns both calls together.
    m_pDoc->GetFormulaCell(aB1)->SetDirty();
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(12), aAddIn.get().getCallCount()); // +2 for each call
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), xFirst->getClaimCount());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xSecond->getClaimCount());

    // A LAMBDA body should not claim volatile results.
    rtl::Reference<TestVolatileResult> xLambda = new TestVolatileResult(cpo::uno::Any(5.0));
    xLambda->setClaimAnswer(true);
    aAddIn.get().setVolatileResult(u"lam"_ustr, xLambda);
    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetString(aC1, u"=LAMBDA(x;TESTFN(\"lam\")+x)(1)"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(6.0, m_pDoc->GetValue(aC1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), xLambda->getClaimCount());

    // Two identical calls in one formula should claim the shared volatile result only once.
    rtl::Reference<TestVolatileResult> xDup = new TestVolatileResult(cpo::uno::Any(4.0));
    aAddIn.get().setVolatileResult(u"dup"_ustr, xDup);
    const ScAddress aD1(3, 0, 0);
    m_pDoc->SetString(aD1, u"=TESTFN(\"dup\")+TESTFN(\"dup\")"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(8.0, m_pDoc->GetValue(aD1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xDup->getClaimCount());

    m_pDoc->DeleteTab(0);
}

// A Busy volatile result should keep the cell pending until it finishes, even when caught by
// IFERROR or inside a LAMBDA, while an already-finished result should not.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testVolatileResultBusyKeepsCellPending)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    ScopedTestAddIn aAddIn;

    // Direct Busy call stays pending until finished.
    rtl::Reference<TestVolatileResult> xBusy = new TestVolatileResult();
    aAddIn.get().setVolatileResult(u"busy"_ustr, xBusy);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTFN(\"busy\")"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    const ScFormulaCell* pA1 = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT(pA1);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT(pA1->IsAsyncResultPending());

    xBusy->finish(cpo::uno::Any(42.0));
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(42.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(!pA1->IsAsyncResultPending());

    // Busy caught by IFERROR shows the fallback value and stays pending.
    rtl::Reference<TestVolatileResult> xCaught = new TestVolatileResult();
    aAddIn.get().setVolatileResult(u"caught"_ustr, xCaught);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetString(aB1, u"=IFERROR(TESTFN(\"caught\");0)"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    const ScFormulaCell* pB1 = m_pDoc->GetFormulaCell(aB1);
    CPPUNIT_ASSERT(pB1);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(aB1));
    CPPUNIT_ASSERT(pB1->IsAsyncResultPending());

    xCaught->finish(cpo::uno::Any(99.0));
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(99.0, m_pDoc->GetValue(aB1));
    CPPUNIT_ASSERT(!pB1->IsAsyncResultPending());

    // Busy caught inside a LAMBDA body keeps the calling cell pending.
    rtl::Reference<TestVolatileResult> xLam = new TestVolatileResult();
    aAddIn.get().setVolatileResult(u"lam"_ustr, xLam);
    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetString(aC1, u"=LAMBDA(x;IFERROR(TESTFN(\"lam\");0)+x)(5)"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    const ScFormulaCell* pC1 = m_pDoc->GetFormulaCell(aC1);
    CPPUNIT_ASSERT(pC1);
    CPPUNIT_ASSERT_EQUAL(5.0, m_pDoc->GetValue(aC1));
    CPPUNIT_ASSERT(pC1->IsAsyncResultPending());

    xLam->finish(cpo::uno::Any(10.0));
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(15.0, m_pDoc->GetValue(aC1));
    CPPUNIT_ASSERT(!pC1->IsAsyncResultPending());

    // A volatile result that starts finished should not mark the cell pending.
    rtl::Reference<TestVolatileResult> xDone = new TestVolatileResult(cpo::uno::Any(7.0));
    aAddIn.get().setVolatileResult(u"done"_ustr, xDone);
    const ScAddress aD1(3, 0, 0);
    m_pDoc->SetString(aD1, u"=TESTFN(\"done\")"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    const ScFormulaCell* pD1 = m_pDoc->GetFormulaCell(aD1);
    CPPUNIT_ASSERT(pD1);
    CPPUNIT_ASSERT_EQUAL(7.0, m_pDoc->GetValue(aD1));
    CPPUNIT_ASSERT(!pD1->IsAsyncResultPending());

    m_pDoc->DeleteTab(0);
}

// A caught Busy cell restored by undo should stay pending and pick up the finished value.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testVolatileResultCaughtBusyRestoredByUndo)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    ScopedTestAddIn aAddIn;

    rtl::Reference<TestVolatileResult> xCaught = new TestVolatileResult();
    aAddIn.get().setVolatileResult(u"caught"_ustr, xCaught);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=IFERROR(TESTFN(\"caught\");0)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA1)->IsAsyncResultPending());

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    aMark.SetMarkArea(ScRange(aA1));
    CPPUNIT_ASSERT(
        m_xDocShell->GetDocFunc().DeleteContents(aMark, InsertDeleteFlags::CONTENTS, true, false));
    m_xDocShell->GetUndoManager()->Undo();
    const ScFormulaCell* pRestored = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT(pRestored);
    CPPUNIT_ASSERT(pRestored->IsAsyncResultPending());
    // Reading the undone cell re-subscribes it while still Busy.
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(pRestored->IsAsyncResultPending());

    {
        // A copy of the cell should also wait for the finished value, except in a clip document.
        CPPUNIT_ASSERT(!pRestored->GetDirty());
        std::unique_ptr<ScFormulaCell> pClone(pRestored->Clone());
        CPPUNIT_ASSERT(pClone->GetDirty());
        ScDocument aClipDoc(SCDOCMODE_CLIP);
        ScFormulaCell aClipClone(*pRestored, aClipDoc, aA1);
        CPPUNIT_ASSERT(aClipClone.IsAsyncResultPending());
        CPPUNIT_ASSERT(!aClipClone.GetDirty());
    }

    xCaught->finish(cpo::uno::Any(99.0));
    CPPUNIT_ASSERT_EQUAL(99.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(!pRestored->IsAsyncResultPending());

    m_pDoc->DeleteTab(0);
}

// A cell should keep a failing volatile call's reason and details only while that error reaches
// the cell result, including through expressions and LAMBDA, and drop them when IFERROR catches it.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testVolatileResultDetailShownForCellError)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    ScopedTestAddIn aAddIn;

    rtl::Reference<TestVolatileResult> xErr = new TestVolatileResult(
        cpo::uno::Any(CreateDoubleError(FormulaError::NoValue)),
        VolatileResultDetail{ u"bad input\nsecond line"_ustr, u"frame1\nframe2"_ustr,
                              OUString() });
    aAddIn.get().setVolatileResult(u"err"_ustr, xErr);

    // Direct call keeps the first reason line and full details for the matching error.
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTFN(\"err\")"_ustr);
    const ScFormulaCell* pA1 = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT(pA1);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT(pA1->HasAddInResultDetail());
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         m_pDoc->GetAddInErrorLine(*pA1, FormulaError::NoValue));
    CPPUNIT_ASSERT(m_pDoc->GetAddInErrorLine(*pA1, FormulaError::DivisionByZero).isEmpty());
    CPPUNIT_ASSERT_EQUAL(u"frame1\nframe2"_ustr, m_pDoc->GetAddInErrorDetails(*pA1));

    // Propagated error keeps the detail because the cell still shows #VALUE!.
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA2, u"=1+TESTFN(\"err\")"_ustr);
    const ScFormulaCell* pA2 = m_pDoc->GetFormulaCell(aA2);
    CPPUNIT_ASSERT(pA2);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA2));
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         m_pDoc->GetAddInErrorLine(*pA2, FormulaError::NoValue));

    // IFERROR replacing the failure with another error should drop the detail.
    const ScAddress aA3(0, 2, 0);
    m_pDoc->SetString(aA3, u"=IFERROR(TESTFN(\"err\");1/0)"_ustr);
    const ScFormulaCell* pA3 = m_pDoc->GetFormulaCell(aA3);
    CPPUNIT_ASSERT(pA3);
    CPPUNIT_ASSERT_EQUAL(FormulaError::DivisionByZero, m_pDoc->GetErrCode(aA3));
    CPPUNIT_ASSERT(!pA3->HasAddInResultDetail());
    CPPUNIT_ASSERT(!m_pDoc->GetAddInResultDetails().contains(pA3));

    // IFERROR replacing the failure with a value should drop the detail.
    const ScAddress aA4(0, 3, 0);
    m_pDoc->SetString(aA4, u"=IFERROR(TESTFN(\"err\");7)"_ustr);
    const ScFormulaCell* pA4 = m_pDoc->GetFormulaCell(aA4);
    CPPUNIT_ASSERT(pA4);
    CPPUNIT_ASSERT_EQUAL(7.0, m_pDoc->GetValue(aA4));
    CPPUNIT_ASSERT(!pA4->HasAddInResultDetail());

    // A LAMBDA body should pass its failure detail up to the calling cell.
    const ScAddress aA5(0, 4, 0);
    m_pDoc->SetString(aA5, u"=LAMBDA(x;TESTFN(\"err\")+x)(1)"_ustr);
    const ScFormulaCell* pA5 = m_pDoc->GetFormulaCell(aA5);
    CPPUNIT_ASSERT(pA5);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA5));
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         m_pDoc->GetAddInErrorLine(*pA5, FormulaError::NoValue));

    // A volatile result without detail support should leave no detail on the cell.
    rtl::Reference<PlainVolatileResult> xPlain
        = new PlainVolatileResult(cpo::uno::Any(CreateDoubleError(FormulaError::NoValue)));
    aAddIn.get().setVolatileResult(u"plain"_ustr, xPlain);
    const ScAddress aA6(0, 5, 0);
    m_pDoc->SetString(aA6, u"=TESTFN(\"plain\")"_ustr);
    const ScFormulaCell* pA6 = m_pDoc->GetFormulaCell(aA6);
    CPPUNIT_ASSERT(pA6);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA6));
    CPPUNIT_ASSERT(!pA6->HasAddInResultDetail());

    // IFERROR whose fallback fails with the same error should not show the replaced call's reason.
    const ScAddress aA7(0, 6, 0);
    m_pDoc->SetString(aA7, u"=IFERROR(TESTFN(\"err\");\"a\"+1)"_ustr);
    const ScFormulaCell* pA7 = m_pDoc->GetFormulaCell(aA7);
    CPPUNIT_ASSERT(pA7);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA7));
    CPPUNIT_ASSERT(!pA7->HasAddInResultDetail());

    // A caught error later in the formula should keep the reason of an earlier uncaught call.
    const ScAddress aA8(0, 7, 0);
    m_pDoc->SetString(aA8, u"=1+TESTFN(\"err\")+IFERROR(1/0;0)"_ustr);
    const ScFormulaCell* pA8 = m_pDoc->GetFormulaCell(aA8);
    CPPUNIT_ASSERT(pA8);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA8));
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         m_pDoc->GetAddInErrorLine(*pA8, FormulaError::NoValue));

    m_pDoc->DeleteTab(0);
}

// Add-in error details should follow a cell across copy, paste, row insertion, and undo, and
// clear when the cell is deleted, overwritten, or fails to compile.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testVolatileResultDetailFollowsCell)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    ScopedTestAddIn aAddIn;

    rtl::Reference<TestVolatileResult> xErr = new TestVolatileResult(
        cpo::uno::Any(CreateDoubleError(FormulaError::NoValue)),
        VolatileResultDetail{ u"bad input"_ustr, u"trace"_ustr, OUString() });
    aAddIn.get().setVolatileResult(xErr);

    const ScAddress aB2(1, 1, 0);
    m_pDoc->SetString(aB2, u"=TESTFN(\"err\")"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aB2));
    const ScFormulaCell* pB2 = m_pDoc->GetFormulaCell(aB2);
    CPPUNIT_ASSERT(pB2);
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         m_pDoc->GetAddInErrorLine(*pB2, FormulaError::NoValue));

    // Copy B2 to clipboard and paste into E2.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    ScDocument aClipDoc(SCDOCMODE_CLIP);
    m_pDoc->CopyToClip(ScClipParam(ScRange(aB2), false), &aClipDoc, &aMark, false, true);
    const ScFormulaCell* pClipCell = aClipDoc.GetFormulaCell(aB2);
    CPPUNIT_ASSERT(pClipCell);
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         aClipDoc.GetAddInErrorLine(*pClipCell, FormulaError::NoValue));

    const ScAddress aE2(4, 1, 0);
    aMark.SetMarkArea(ScRange(aE2));
    m_pDoc->CopyFromClip(ScRange(aE2), aMark, InsertDeleteFlags::ALL, nullptr, &aClipDoc);
    const ScFormulaCell* pE2 = m_pDoc->GetFormulaCell(aE2);
    CPPUNIT_ASSERT(pE2);
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         m_pDoc->GetAddInErrorLine(*pE2, FormulaError::NoValue));

    // Insert a row above to shift B2 and E2 down to row 3.
    CPPUNIT_ASSERT(m_pDoc->InsertRow(ScRange(0, 0, 0, m_pDoc->MaxCol(), 0, 0)));
    const ScAddress aB3(1, 2, 0);
    const ScAddress aE3(4, 2, 0);
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         m_pDoc->GetAddInErrorLine(*m_pDoc->GetFormulaCell(aB3),
                                                   FormulaError::NoValue));
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         m_pDoc->GetAddInErrorLine(*m_pDoc->GetFormulaCell(aE3),
                                                   FormulaError::NoValue));

    // Delete B3 and then undo to verify the detail is removed and restored.
    CPPUNIT_ASSERT_EQUAL(std::size_t(2), m_pDoc->GetAddInResultDetails().size());
    aMark.SetMarkArea(ScRange(aB3));
    CPPUNIT_ASSERT(
        m_xDocShell->GetDocFunc().DeleteContents(aMark, InsertDeleteFlags::CONTENTS, true, false));
    CPPUNIT_ASSERT_EQUAL(std::size_t(1), m_pDoc->GetAddInResultDetails().size());
    m_xDocShell->GetUndoManager()->Undo();
    CPPUNIT_ASSERT_EQUAL(std::size_t(2), m_pDoc->GetAddInResultDetails().size());
    CPPUNIT_ASSERT_EQUAL(u"bad input"_ustr,
                         m_pDoc->GetAddInErrorLine(*m_pDoc->GetFormulaCell(aB3),
                                                   FormulaError::NoValue));

    // Overwrite B3 and E3 with a value and a plain formula.
    m_pDoc->SetValue(aB3, 1.0);
    m_pDoc->SetString(aE3, u"=1+1"_ustr);
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    // Recalculate a formula with a syntax error to clear any stored detail.
    {
        sc::AutoCalcSwitch aOff(*m_pDoc, false);
        const ScAddress aF1(5, 0, 0);
        m_pDoc->SetString(aF1, u"=1+"_ustr);
        ScFormulaCell* pF1 = m_pDoc->GetFormulaCell(aF1);
        CPPUNIT_ASSERT(pF1);
        CPPUNIT_ASSERT(m_pDoc->SetAddInResultDetail(
            *pF1, { u"stale"_ustr, OUString(), FormulaError::NoValue, OUString() }));
        CPPUNIT_ASSERT(pF1->HasAddInResultDetail());
        pF1->SetChanged(false);
        m_pDoc->CalcAll();
        CPPUNIT_ASSERT(!pF1->HasAddInResultDetail());
        CPPUNIT_ASSERT(pF1->IsChanged());
        CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());
    }

    m_pDoc->DeleteTab(0);
}

// A cell should store output reported by a volatile add-in call, including inside a LAMBDA body,
// and clear it when a later result reports no output.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testVolatileResultOutputKept)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    ScopedTestAddIn aAddIn;

    rtl::Reference<TestVolatileResult> xOut = new TestVolatileResult(
        cpo::uno::Any(42.0),
        VolatileResultDetail{ OUString(), OUString(), u"line1\nline2"_ustr });
    aAddIn.get().setVolatileResult(u"out"_ustr, xOut);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTFN(\"out\")"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    const ScFormulaCell* pA1 = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT(pA1);
    CPPUNIT_ASSERT_EQUAL(42.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(pA1->HasAddInResultDetail());
    CPPUNIT_ASSERT_EQUAL(u"line1\nline2"_ustr, m_pDoc->GetAddInOutput(*pA1));
    CPPUNIT_ASSERT(m_pDoc->GetAddInErrorLine(*pA1, FormulaError::NoValue).isEmpty());

    xOut->finish(cpo::uno::Any(43.0));
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(43.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(!pA1->HasAddInResultDetail());
    CPPUNIT_ASSERT(m_pDoc->GetAddInOutput(*pA1).isEmpty());
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    // A LAMBDA body should pass its volatile output up to the calling cell.
    rtl::Reference<TestVolatileResult> xLamOut = new TestVolatileResult(
        cpo::uno::Any(5.0), VolatileResultDetail{ OUString(), OUString(), u"from lambda"_ustr });
    aAddIn.get().setVolatileResult(u"lamout"_ustr, xLamOut);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetString(aB1, u"=LAMBDA(x;TESTFN(\"lamout\")+x)(1)"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    const ScFormulaCell* pB1 = m_pDoc->GetFormulaCell(aB1);
    CPPUNIT_ASSERT(pB1);
    CPPUNIT_ASSERT_EQUAL(6.0, m_pDoc->GetValue(aB1));
    CPPUNIT_ASSERT_EQUAL(u"from lambda"_ustr, m_pDoc->GetAddInOutput(*pB1));

    m_pDoc->DeleteTab(0);
}

// Add-in cell queries should match direct and named-expression calls case-insensitively and mark
// only matching cells dirty.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testAddInCellPositions)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    ScopedTestAddIn aAddIn;

    // Define a name whose formula calls the test add-in.
    CPPUNIT_ASSERT(m_pDoc->GetRangeName().insert(std::make_unique<ScRangeData>(
        *m_pDoc, u"MyAddIn"_ustr, u"TESTFN(\"named\")"_ustr, ScAddress(0, 0, 0),
        ScRangeData::Type::Name, formula::FormulaGrammar::GRAM_NATIVE)));

    const ScAddress aA1(0, 0, 0);
    const ScAddress aB2(1, 1, 0);
    const ScAddress aC1(2, 0, 0);
    const ScAddress aD1(3, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTFN(\"direct\")"_ustr);
    m_pDoc->SetString(aB2, u"=MyAddIn"_ustr);
    m_pDoc->SetString(aC1, u"=ISEVEN(2)"_ustr);
    m_pDoc->SetString(aD1, u"=1+1"_ustr);
    m_pDoc->CalcAll();

    const ScFormulaCell* pA1 = m_pDoc->GetFormulaCell(aA1);
    const ScFormulaCell* pB2 = m_pDoc->GetFormulaCell(aB2);
    const ScFormulaCell* pC1 = m_pDoc->GetFormulaCell(aC1);
    const ScFormulaCell* pD1 = m_pDoc->GetFormulaCell(aD1);
    CPPUNIT_ASSERT(pA1);
    CPPUNIT_ASSERT(pB2);
    CPPUNIT_ASSERT(pC1);
    CPPUNIT_ASSERT(pD1);

    CPPUNIT_ASSERT(ScDocument::CallsAddIn(*pA1, TestAddIn::SERVICE_NAME));
    CPPUNIT_ASSERT(ScDocument::CallsAddIn(*pA1, u"SC.QA.TESTADDIN"));
    CPPUNIT_ASSERT(ScDocument::CallsAddIn(*pB2, TestAddIn::SERVICE_NAME));
    CPPUNIT_ASSERT(!ScDocument::CallsAddIn(*pA1, u"sc.qa.TestAddI"));
    CPPUNIT_ASSERT(!ScDocument::CallsAddIn(*pA1, u""));
    CPPUNIT_ASSERT(!ScDocument::CallsAddIn(*pC1, TestAddIn::SERVICE_NAME));
    CPPUNIT_ASSERT(!ScDocument::CallsAddIn(*pD1, TestAddIn::SERVICE_NAME));

    const std::vector<ScAddress> aPositions
        = m_pDoc->GetAddInCellPositions(0, TestAddIn::SERVICE_NAME);
    CPPUNIT_ASSERT_EQUAL(std::size_t(2), aPositions.size());
    CPPUNIT_ASSERT_EQUAL(aA1, aPositions[0]);
    CPPUNIT_ASSERT_EQUAL(aB2, aPositions[1]);

    // Only cells calling the named add-in service should be marked dirty.
    CPPUNIT_ASSERT(!m_pDoc->SetAddInCellsDirty(u"sc.qa.NoSuchAddIn"));
    CPPUNIT_ASSERT(m_pDoc->SetAddInCellsDirty(TestAddIn::SERVICE_NAME));
    CPPUNIT_ASSERT(pA1->GetDirty());
    CPPUNIT_ASSERT(pB2->GetDirty());
    CPPUNIT_ASSERT(!pC1->GetDirty());
    CPPUNIT_ASSERT(!pD1->GetDirty());

    m_pDoc->DeleteTab(0);
}

// Error cases: control errors stay coded

// Control errors in a range or matrix argument should stay errors rather than converting to
// error names.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testControlErrorsNotPassedAsText)
{
    // A Busy cell in a range argument still fails conversion.
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA2, u"=1/0"_ustr);
    m_pDoc->CalcAll();
    ScFormulaCell* pA2 = m_pDoc->GetFormulaCell(aA2);
    CPPUNIT_ASSERT(pA2);
    pA2->SetResultError(FormulaError::Busy);

    cpo::uno::Any aAny;
    CPPUNIT_ASSERT(!ScRangeToSequence::FillMixedArray(aAny, *m_pDoc, ScRange(aA2),
                                                      /*bAllowNV=*/false,
                                                      /*bErrorsAsText=*/true));
    m_pDoc->DeleteTab(0);

    // Circular and Busy elements in a matrix stay coded as errors.
    struct Row
    {
        const char* pName;
        FormulaError eErr;
    };
    const Row aControlErrors[] = {
        { "CircularReference", FormulaError::CircularReference },
        { "RetryCircular", FormulaError::RetryCircular },
        { "Busy", FormulaError::Busy },
    };

    ScMatrixRef pMatrix = new ScMatrix(1, 1);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
    for (const Row& rRow : aControlErrors)
    {
        pMatrix->PutError(rRow.eErr, 0, 0);
        CPPUNIT_ASSERT_MESSAGE(rRow.pName,
                               ScRangeToSequence::FillMixedArray(aAny, pMatrix.get(),
                                                                 /*bDataTypes=*/false,
                                                                 /*bErrorsAsText=*/true));
        CPPUNIT_ASSERT_MESSAGE(rRow.pName, aAny >>= aGrid);
        double fVal = 0.0;
        CPPUNIT_ASSERT_MESSAGE(rRow.pName, aGrid[0][0] >>= fVal);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, rRow.eErr, GetDoubleErrorValue(fVal));
    }
}

// A Busy element in a matrix argument should leave the formula Busy without calling a
// function that takes errors as text.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testAddInErrorsAsTextMatrixBusy)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetValue(aA1, 10.0);
    m_pDoc->SetString(aA2, u"=1/0"_ustr);
    m_pDoc->CalcAll();
    ScFormulaCell* pA2 = m_pDoc->GetFormulaCell(aA2);
    CPPUNIT_ASSERT(pA2);
    pA2->SetResultError(FormulaError::Busy);

    ScopedTestAddIn aAddIn(AddInFunctionCapability::ERRORS_AS_TEXT, 0);
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    const ScAddress aC1(2, 0, 0);
    m_pDoc->InsertMatrixFormula(aC1.Col(), aC1.Row(), aC1.Col(), aC1.Row(), aMark,
                                u"=TESTFN(\"matrix\";A1:A2+0)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aC1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), aAddIn.get().getCallCount());
    m_pDoc->DeleteTab(0);
}

// A range holding an error cell and an image cell should give Err:504 for a function that
// takes errors as text, since only the image fails the call.
CPPUNIT_TEST_FIXTURE(TestAddInCapabilities, testAddInErrorsAsTextRangeWithImage)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA1, u"=1/0"_ustr);
    m_pDoc->SetString(aA2, u"=1"_ustr);
    m_pDoc->CalcAll();
    ScFormulaCell* pA2 = m_pDoc->GetFormulaCell(aA2);
    CPPUNIT_ASSERT(pA2);
    Bitmap aBitmap(Size(1, 1), vcl::PixelFormat::N24_BPP);
    aBitmap.Erase(COL_LIGHTRED);
    const formula::FormulaConstTokenRef xImage(new ScImageToken(Graphic(aBitmap)));
    pA2->SetResultToken(xImage.get());

    ScopedTestAddIn aAddIn(AddInFunctionCapability::ERRORS_AS_TEXT, 0);
    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetString(aC1, u"=TESTFN(\"range\";A1:A2)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalParameter, m_pDoc->GetErrCode(aC1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), aAddIn.get().getCallCount());
    m_pDoc->DeleteTab(0);
}

// Error cases: detail formatting, capping, and hidden formulas

// Error reasons should keep only the trimmed first line without control or bidi characters,
// capped at 512 UTF-16 units, while details and output should keep line feeds and tabs.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testVolatileResultDetailSanitizedAndCapped)
{
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=NA()"_ustr);
    m_pDoc->CalcAll();
    ScFormulaCell* pCell = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT(pCell);

    const auto lineOf = [&](const OUString& rReason) {
        m_pDoc->SetAddInResultDetail(
            *pCell, { rReason, OUString(), FormulaError::NotAvailable, OUString() });
        return m_pDoc->GetAddInErrorLine(*pCell, FormulaError::NotAvailable);
    };

    CPPUNIT_ASSERT_EQUAL(u"first"_ustr, lineOf(u"first\nsecond"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"first"_ustr, lineOf(u"first\r\nsecond"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"first"_ustr, lineOf(u"first\rsecond"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"first"_ustr, lineOf(u"first\u2028second"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"first"_ustr, lineOf(u"first\u2029second"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"first"_ustr, lineOf(u" \tfirst\x01 \x7f"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"ab"_ustr, lineOf(u"a\u0085\u009f\u061c\u200e\u200f\u202e\u2066b"_ustr));
    CPPUNIT_ASSERT(lineOf(u" \t\nsecond"_ustr).isEmpty());

    const OUString aExact = OUString::Concat(RepeatedUChar('a', 512)) + "\nsecond";
    CPPUNIT_ASSERT_EQUAL(aExact.copy(0, 512), lineOf(aExact));

    const OUString aOverOne = lineOf(OUString::Concat(RepeatedUChar('a', 513)));
    CPPUNIT_ASSERT_EQUAL(OUString(RepeatedUChar('a', 512) + u"\u2026"), aOverOne);

    const OUString aLong = lineOf(OUString::Concat(RepeatedUChar('a', 600)));
    CPPUNIT_ASSERT_EQUAL(OUString(RepeatedUChar('a', 512) + u"\u2026"), aLong);

    // A surrogate pair straddling the cap should be omitted whole, leaving 511 units plus ellipsis.
    const OUString aPair = lineOf(OUString::Concat(RepeatedUChar('a', 511)) + u"\U0001F600"
                                  + RepeatedUChar('a', 10));
    CPPUNIT_ASSERT_EQUAL(OUString(RepeatedUChar('a', 511) + u"\u2026"), aPair);

    // Details and output should keep line feeds and tabs, stripping other control and bidi chars.
    const OUString aRaw(u"Line1\r\n\tx\x1b\x7f\u0085\u202e!\nend"_ustr);
    CPPUNIT_ASSERT(m_pDoc->SetAddInResultDetail(
        *pCell, { u"why"_ustr, aRaw, FormulaError::NotAvailable, aRaw }));
    CPPUNIT_ASSERT_EQUAL(u"Line1\n\tx!\nend"_ustr, m_pDoc->GetAddInErrorDetails(*pCell));
    CPPUNIT_ASSERT_EQUAL(u"Line1\n\tx!\nend"_ustr, m_pDoc->GetAddInOutput(*pCell));

    m_pDoc->DeleteTab(0);
}

// Protecting a sheet with hidden formulas or hidden cells should hide the error reason, details,
// and output while keeping the stored entry intact.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testVolatileResultDetailHiddenByProtection)
{
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=NA()"_ustr);
    m_pDoc->CalcAll();
    ScFormulaCell* pCell = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT(pCell);
    CPPUNIT_ASSERT(m_pDoc->SetAddInResultDetail(
        *pCell, { u"secret reason"_ustr, u"secret trace"_ustr, FormulaError::NotAvailable,
                  u"secret output"_ustr }));

    const auto setFlags = [&](bool bHideFormula, bool bHideCell, bool bHidePrint) {
        m_pDoc->ApplyAttr(aA1.Col(), aA1.Row(), aA1.Tab(),
                          ScProtectionAttr(true, bHideFormula, bHideCell, bHidePrint));
    };
    const auto checkShown = [&](bool bShown) {
        CPPUNIT_ASSERT_EQUAL(bShown ? u"secret reason"_ustr : OUString(),
                             m_pDoc->GetAddInErrorLine(*pCell, FormulaError::NotAvailable));
        CPPUNIT_ASSERT_EQUAL(bShown ? u"secret trace"_ustr : OUString(),
                             m_pDoc->GetAddInErrorDetails(*pCell));
        CPPUNIT_ASSERT_EQUAL(bShown ? u"secret output"_ustr : OUString(),
                             m_pDoc->GetAddInOutput(*pCell));
        CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().contains(pCell));
    };

    // Without sheet protection, cell hide flags should hide nothing.
    checkShown(true);
    setFlags(true, false, false);
    checkShown(true);
    setFlags(false, true, false);
    checkShown(true);

    ScTableProtection aProtect;
    aProtect.setProtected(true);
    m_pDoc->SetTabProtection(0, &aProtect);
    checkShown(false); // hidden cell
    setFlags(true, false, false);
    checkShown(false); // hidden formula
    setFlags(false, false, true);
    checkShown(true); // hide when printing only
    setFlags(false, false, false);
    checkShown(true);

    setFlags(true, true, false);
    checkShown(false);
    m_pDoc->SetTabProtection(0, nullptr);
    checkShown(true);

    m_pDoc->DeleteTab(0);
}

// Error cases: volatile result claim

// A rerun that fails should show its error, not the result it was rerun for.
CPPUNIT_TEST_FIXTURE(TestAddInVolatileResult, testVolatileResultClaimRerunThrows)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    ScopedTestAddIn aAddIn;

    rtl::Reference<TestVolatileResult> xRes = new TestVolatileResult(cpo::uno::Any(10.0));
    aAddIn.get().setVolatileResult(u"rerun"_ustr, xRes);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=TESTFN(\"rerun\")"_ustr);
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(10.0, m_pDoc->GetValue(aA1));

    xRes->setClaimAnswer(true);
    aAddIn.get().setThrowFromCall(aAddIn.get().getCallCount() + 2); // the rerun call
    m_pDoc->GetFormulaCell(aA1)->SetDirty();
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aAddIn.get().getCallCount());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xRes->getClaimCount());
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalArgument, m_pDoc->GetErrCode(aA1));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
