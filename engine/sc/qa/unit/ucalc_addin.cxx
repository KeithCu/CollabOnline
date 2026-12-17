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
#include <compiler.hxx>
#include <formulacell.hxx>
#include <global.hxx>
#include <markdata.hxx>
#include <parclass.hxx>
#include <rangeseq.hxx>
#include <scmatrix.hxx>
#include <scopetools.hxx>
#include <token.hxx>
#include <tokenarray.hxx>

#include <com/sun/star/lang/XMultiServiceFactory.hpp>
#include <com/sun/star/lang/XServiceInfo.hpp>
#include <com/sun/star/sheet/FormulaLanguage.hpp>
#include <comphelper/processfactory.hxx>
#include <cppuhelper/supportsservice.hxx>
#include <cppuhelper/weak.hxx>
#include <cpo/uno/Any.hxx>
#include <cpo/uno/Sequence.hxx>
#include <formula/FormulaCompiler.hxx>
#include <formula/errorcodes.hxx>
#include <formula/paramclass.hxx>
#include <formula/token.hxx>
#include <org/collaboraoffice/sheet/AddInFunctionCapability.hpp>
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
}

class TestAddInCapabilities : public ScUcalcTestBase
{
};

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

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
