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

#include <compiler.hxx>
#include <formulacell.hxx>
#include <math.hxx>
#include <patattr.hxx>
#include <scitems.hxx>
#include <scopetools.hxx>
#include <tokenarray.hxx>

#include <formula/errorcodes.hxx>
#include <i18nlangtag/lang.h>
#include <svl/intitem.hxx>
#include <svl/numformat.hxx>
#include <svl/zforlist.hxx>

#include <limits>
#include <memory>
#include <string_view>
#include <vector>

using namespace formula;

class TestSpilledRange : public ScUcalcTestBase
{
};

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperator)
{
    // The # postfix operator on the origin of a 1x4 matrix formula
    // expands to the spill range, so SUM(A1#) totals all four values.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(1, 0, 0), 10.0);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 20.0);
    m_pDoc->SetValue(ScAddress(1, 2, 0), 30.0);
    m_pDoc->SetValue(ScAddress(1, 3, 0), 40.0);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 3, aMark, u"=B1:B4"_ustr);

    ScFormulaCell* pFC = m_pDoc->GetFormulaCell(ScAddress(0, 0, 0));
    CPPUNIT_ASSERT(pFC);
    CPPUNIT_ASSERT_EQUAL(ScMatrixMode::Formula, pFC->GetMatrixFlag());
    SCCOL nCols = 0;
    SCROW nRows = 0;
    pFC->GetMatColsRows(nCols, nRows);
    CPPUNIT_ASSERT_EQUAL(static_cast<SCCOL>(1), nCols);
    CPPUNIT_ASSERT_EQUAL(static_cast<SCROW>(4), nRows);

    m_pDoc->SetString(ScAddress(2, 0, 0), u"=SUM(A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(100.0, m_pDoc->GetValue(ScAddress(2, 0, 0)));

    m_pDoc->SetString(ScAddress(2, 1, 0), u"=COUNT(A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(4.0, m_pDoc->GetValue(ScAddress(2, 1, 0)));

    CPPUNIT_ASSERT_EQUAL(u"=SUM(A1#)"_ustr, m_pDoc->GetFormula(2, 0, 0));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorOnNumberCell)
{
    // # on a plain value cell reports #REF!. The operator requires
    // its operand to be the master cell of a dynamic-array formula.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(0, 0, 0), 42.0);
    m_pDoc->SetString(ScAddress(1, 0, 0), u"=A1#"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(ScAddress(1, 0, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorOnStringCell)
{
    // # on a plain string cell reports #REF!.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetString(ScAddress(0, 0, 0), u"hello"_ustr);
    m_pDoc->SetString(ScAddress(1, 0, 0), u"=A1#"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(ScAddress(1, 0, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorOnNonMasterFormula)
{
    // # on a plain formula cell that is not a dynamic-array master
    // falls back to that cell's value. Only a master triggers the
    // spill expansion.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetString(ScAddress(0, 0, 0), u"=1+2"_ustr);
    m_pDoc->SetString(ScAddress(1, 0, 0), u"=A1#"_ustr);
    CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(ScAddress(1, 0, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeNeedsOneCellToNameAMaster)
{
    // The # refers to the master cell before it, so an operand wider than one cell has no
    // master and gives #REF!. A union list is used because a plain range before a # is
    // reduced to the cell it lines up with during the parse and never arrives as a range.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(4, 0, 0), 10.0);
    m_pDoc->SetValue(ScAddress(4, 1, 0), 20.0);

    // Master at A1 spills =E1:E2 into A1:A2.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 1, aMark, u"=E1:E2"_ustr);

    m_pDoc->SetString(ScAddress(6, 0, 0), u"=(A1~E1)#"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(ScAddress(6, 0, 0)));

    // The list gets there the same way with the spill range as its second part.
    m_pDoc->SetString(ScAddress(6, 1, 0), u"=(E1~A1)#"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(ScAddress(6, 1, 0)));

    // A matrix formula and a dynamic-array master parse without working out implicit
    // intersections, so a range before the # arrives whole in those too.
    m_pDoc->InsertMatrixFormula(6, 2, 6, 2, aMark, u"=(E1:E2)#"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(ScAddress(6, 2, 0)));

    // The range is one operand of the #, not a matrix walked cell by cell, so the master
    // gives one error and spills nothing. The value below it would force #SPILL! if it did.
    m_pDoc->SetValue(ScAddress(7, 1, 0), 5.0);
    m_pDoc->InsertMatrixFormula(7, 0, 7, 0, aMark, u"=(E1:E2)#"_ustr, nullptr,
                                formula::FormulaGrammar::GRAM_DEFAULT,
                                /*bDynamicArrayMaster=*/true);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(ScAddress(7, 0, 0)));

    m_pDoc->SetValue(ScAddress(8, 1, 0), 5.0);
    m_pDoc->InsertMatrixFormula(8, 0, 8, 0, aMark, u"=E1:E2#"_ustr, nullptr,
                                formula::FormulaGrammar::GRAM_DEFAULT,
                                /*bDynamicArrayMaster=*/true);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(ScAddress(8, 0, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorImplicitIntersection)
{
    // A # reference in a cell that does not promote to a dynamic-array
    // master reduces by implicit intersection on the spill range. The
    // cell takes the slot of the spill range aligned with the formula
    // position, or #VALUE! when the formula sits outside the spill
    // range. Cells set through SetString are not eligible for
    // promotion, so they take this path.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    // Master at A1 spills =B1:B3 with 10, 20 and 30 into A1:A3.
    m_pDoc->SetValue(ScAddress(1, 0, 0), 10.0);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 20.0);
    m_pDoc->SetValue(ScAddress(1, 2, 0), 30.0);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 2, aMark, u"=B1:B3"_ustr);

    // The reference cells E1..E3 sit in rows aligned with the spill
    // range. Each picks the slot of A1# matching its own row. E4
    // sits one row past the spill range, so the cell reports
    // #VALUE! through implicit intersection failure.
    m_pDoc->SetString(ScAddress(4, 0, 0), u"=A1#"_ustr);
    m_pDoc->SetString(ScAddress(4, 1, 0), u"=A1#"_ustr);
    m_pDoc->SetString(ScAddress(4, 2, 0), u"=A1#"_ustr);
    m_pDoc->SetString(ScAddress(4, 3, 0), u"=A1#"_ustr);

    CPPUNIT_ASSERT_EQUAL(10.0, m_pDoc->GetValue(ScAddress(4, 0, 0)));
    CPPUNIT_ASSERT_EQUAL(20.0, m_pDoc->GetValue(ScAddress(4, 1, 0)));
    CPPUNIT_ASSERT_EQUAL(30.0, m_pDoc->GetValue(ScAddress(4, 2, 0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(ScAddress(4, 3, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorRespills)
{
    // A freshly typed =A1# intends an array result, so it promotes to
    // a dynamic-array master and spills the referenced range again
    // instead of collapsing to the row-aligned value.
    m_pDoc->SetAutoCalc(false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(1, 0, 0), 10.0);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 20.0);
    m_pDoc->SetValue(ScAddress(1, 2, 0), 30.0);

    // Master at A1 spills =B1:B3 into A1:A3.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 2, aMark, u"=B1:B3"_ustr);

    // Enter =A1# at E1 the way the UI does: eligible for promotion.
    ScAddress aRefPos(4, 0, 0);
    ScCompiler aComp(*m_pDoc, aRefPos, m_pDoc->GetGrammar(), false, false);
    std::unique_ptr<ScTokenArray> pCode = aComp.CompileString(u"=A1#"_ustr);
    auto pRef = new ScFormulaCell(*m_pDoc, aRefPos, std::move(pCode));
    pRef->SetAutoDynamicArrayEligible(true);
    m_pDoc->SetFormulaCell(aRefPos, pRef);

    m_pDoc->SetAutoCalc(true);
    m_pDoc->CalcAll();

    // E1 became a master covering three rows and spilled its values
    // into E1:E3.
    CPPUNIT_ASSERT(pRef->IsDynamicArrayMaster());
    SCCOL nCols = 0;
    SCROW nRows = 0;
    pRef->GetMatColsRows(nCols, nRows);
    CPPUNIT_ASSERT_EQUAL(static_cast<SCCOL>(1), nCols);
    CPPUNIT_ASSERT_EQUAL(static_cast<SCROW>(3), nRows);
    CPPUNIT_ASSERT_EQUAL(10.0, m_pDoc->GetValue(ScAddress(4, 0, 0)));
    CPPUNIT_ASSERT_EQUAL(20.0, m_pDoc->GetValue(ScAddress(4, 1, 0)));
    CPPUNIT_ASSERT_EQUAL(30.0, m_pDoc->GetValue(ScAddress(4, 2, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorIsRef)
{
    // A # spilled-range reference answers ISREF as a reference, even
    // though it evaluates to a matrix. A plain computed matrix is not
    // a reference.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(1, 0, 0), 10.0);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 20.0);

    // Master at A1 spills =B1:B2 into A1:A2.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 1, aMark, u"=B1:B2"_ustr);

    m_pDoc->SetString(ScAddress(4, 0, 0), u"=ISREF(A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(4, 0, 0)));

    // A matrix that carries no source range stays a non-reference.
    m_pDoc->SetString(ScAddress(4, 1, 0), u"=ISREF(MUNIT(2))"_ustr);
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(ScAddress(4, 1, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorIsFormula)
{
    // ISFORMULA over a # spilled-range reference reports per cell of the
    // spill range, the same as over the plain range: the master is a
    // formula, the cells it spilled into are not.
    m_pDoc->SetAutoCalc(false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetString(ScAddress(0, 0, 0), u"=1+10"_ustr);
    m_pDoc->SetString(ScAddress(0, 1, 0), u"=1+20"_ustr);
    m_pDoc->SetString(ScAddress(0, 2, 0), u"=1+30"_ustr);

    // B2 spills =A1:A3 into B2:B4 as a dynamic-array master.
    ScAddress aPos(1, 1, 0);
    ScCompiler aComp(*m_pDoc, aPos, m_pDoc->GetGrammar(), false, false);
    std::unique_ptr<ScTokenArray> pCode = aComp.CompileString(u"=A1:A3"_ustr);
    auto pCell = new ScFormulaCell(*m_pDoc, aPos, std::move(pCode));
    pCell->SetAutoDynamicArrayEligible(true);
    m_pDoc->SetFormulaCell(aPos, pCell);
    m_pDoc->SetAutoCalc(true);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT(pCell->IsDynamicArrayMaster());

    // In an array context, ISFORMULA(B2#) gives one formula (the master)
    // then two non-formula spilled cells, matching ISFORMULA(B2:B4).
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(3, 0, 3, 2, aMark, u"=ISFORMULA(B2#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(3, 0, 0)));
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(ScAddress(3, 1, 0)));
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(ScAddress(3, 2, 0)));

    // In a plain cell it reduces by implicit intersection to the
    // row-aligned cell: the master row is a formula, a spilled row is
    // not.
    m_pDoc->SetString(ScAddress(5, 1, 0), u"=ISFORMULA(B2#)"_ustr);
    m_pDoc->SetString(ScAddress(5, 2, 0), u"=ISFORMULA(B2#)"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(5, 1, 0)));
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(ScAddress(5, 2, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorInheritsFormat)
{
    // A # reference that collapses to a single value keeps the number
    // format of the spill-range cell it resolves to, the same as a
    // plain reference to that cell would. A fractional value also
    // survives without being truncated to a whole number.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(1, 0, 0), 43831.5);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 43832.5);
    m_pDoc->SetValue(ScAddress(1, 2, 0), 43833.5);

    // Master at A1 spills =B1:B3 into A1:A3.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 2, aMark, u"=B1:B3"_ustr);

    // Give the spill cells a date format.
    SvNumberFormatter* pFormatter = m_pDoc->GetFormatTable();
    sal_uInt32 nDateFormat = pFormatter->GetFormatIndex(NF_DATE_SYS_DDMMYYYY, LANGUAGE_ENGLISH_US);
    ScPatternAttr aFormatAttr(m_pDoc->getCellAttributeHelper());
    aFormatAttr.ItemSetPut(SfxUInt32Item(ATTR_VALUE_FORMAT, nDateFormat));
    m_pDoc->ApplyPatternAreaTab(0, 0, 0, 2, 0, aFormatAttr);

    // E2 collapses A1# to the row-aligned slot, keeping its value and
    // date format.
    m_pDoc->SetString(ScAddress(4, 1, 0), u"=A1#"_ustr);
    CPPUNIT_ASSERT_EQUAL(43832.5, m_pDoc->GetValue(ScAddress(4, 1, 0)));
    CPPUNIT_ASSERT_EQUAL(SvNumFormatType::DATE,
                         pFormatter->GetType(m_pDoc->GetNumberFormat(4, 1, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorMultiColumn)
{
    // # on the origin of a 2x3 matrix expands to all six cells.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(2, 0, 0), 1.0);
    m_pDoc->SetValue(ScAddress(3, 0, 0), 2.0);
    m_pDoc->SetValue(ScAddress(2, 1, 0), 3.0);
    m_pDoc->SetValue(ScAddress(3, 1, 0), 4.0);
    m_pDoc->SetValue(ScAddress(2, 2, 0), 5.0);
    m_pDoc->SetValue(ScAddress(3, 2, 0), 6.0);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 1, 2, aMark, u"=C1:D3"_ustr);

    m_pDoc->SetString(ScAddress(4, 0, 0), u"=SUM(A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(21.0, m_pDoc->GetValue(ScAddress(4, 0, 0)));

    m_pDoc->SetString(ScAddress(4, 1, 0), u"=ROWS(A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(ScAddress(4, 1, 0)));

    m_pDoc->SetString(ScAddress(4, 2, 0), u"=COLUMNS(A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(ScAddress(4, 2, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorOnNonMasterMatrixCell)
{
    // # on a non-master slot of a spilled matrix reports #REF!. Only
    // the master cell of the dynamic-array formula is a valid operand
    // for the spill expansion.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(1, 0, 0), 10.0);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 20.0);
    m_pDoc->SetValue(ScAddress(1, 2, 0), 30.0);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 2, aMark, u"=B1:B3"_ustr);

    // A2 is a non-master slot of the A1:A3 spill range, so =A2# is
    // an illegal reference.
    m_pDoc->SetString(ScAddress(2, 0, 0), u"=A2#"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(ScAddress(2, 0, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorEmptyCell)
{
    // # on an empty cell reports #REF!. An empty cell is not a
    // dynamic-array master, so the operator has no spill range
    // to expand.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetString(ScAddress(1, 0, 0), u"=A1#"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(ScAddress(1, 0, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorInExpression)
{
    // # composes with arithmetic and aggregating functions.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(1, 0, 0), 5.0);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 15.0);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 1, aMark, u"=B1:B2"_ustr);

    m_pDoc->SetString(ScAddress(2, 0, 0), u"=SUM(A1#)+100"_ustr);
    CPPUNIT_ASSERT_EQUAL(120.0, m_pDoc->GetValue(ScAddress(2, 0, 0)));

    CPPUNIT_ASSERT_EQUAL(u"=SUM(A1#)+100"_ustr, m_pDoc->GetFormula(2, 0, 0));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeKeepsItsPlaceThroughAnOperator)
{
    // An operator over a # spilled range gives one value per cell, so the result sits at
    // that range.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(4, 0, 0), 100.0);
    m_pDoc->SetValue(ScAddress(4, 1, 0), 200.0);
    m_pDoc->SetValue(ScAddress(4, 2, 0), 400.0);

    // Master at A1 spills =E1:E3 into A1:A3.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 2, aMark, u"=E1:E3"_ustr);

    // Each cell takes the percent of the spilled value in its own row.
    m_pDoc->SetString(ScAddress(6, 0, 0), u"=A1#%"_ustr);
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(6, 0, 0)));
    m_pDoc->SetString(ScAddress(6, 1, 0), u"=A1#%"_ustr);
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(ScAddress(6, 1, 0)));

    // One row past the spill range there is no value to line up with.
    m_pDoc->SetString(ScAddress(6, 3, 0), u"=A1#%"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(ScAddress(6, 3, 0)));

    // SUM takes an array, so it gets all the percents, not just one.
    m_pDoc->SetString(ScAddress(7, 0, 0), u"=SUM(A1#%)"_ustr);
    CPPUNIT_ASSERT_EQUAL(7.0, m_pDoc->GetValue(ScAddress(7, 0, 0)));

    // An explicit @ takes the first percent, not the row's, as they are not the cells' own values.
    m_pDoc->SetString(ScAddress(9, 1, 0), u"=@(A1#%)"_ustr);
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(9, 1, 0)));

    // The spill range references its cells. The percents are the operator's own values, so
    // they sit at that range without referencing it.
    m_pDoc->SetString(ScAddress(8, 0, 0), u"=ISREF(A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(8, 0, 0)));
    m_pDoc->SetString(ScAddress(8, 1, 0), u"=ISREF(A1#%)"_ustr);
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(ScAddress(8, 1, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeAsReferenceOperatorOperand)
{
    // The reference operators take a # spilled range as the range it stands for. They pop it
    // as a matrix that carries the range, and since they work on ranges they use the range
    // and leave the values alone.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetValue(ScAddress(4, 0, 0), 10.0);
    m_pDoc->SetValue(ScAddress(4, 1, 0), 20.0);
    m_pDoc->SetValue(ScAddress(4, 2, 0), 30.0);

    // Master at A1 spills =E1:E3 into A1:A3.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 2, aMark, u"=E1:E3"_ustr);

    // B2 and C1 sit outside the spill range, so each operator's result is a distinct sum.
    m_pDoc->SetValue(ScAddress(1, 1, 0), 7.0);
    m_pDoc->SetValue(ScAddress(2, 0, 0), 5.0);

    // The intersection of A1:C2 with the spill range A1:A3 is A1:A2, whichever side the
    // spill range is on.
    m_pDoc->SetString(ScAddress(6, 0, 0), u"=SUM(A1:C2!A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(30.0, m_pDoc->GetValue(ScAddress(6, 0, 0)));
    // The parentheses keep the # away from the intersection operator, because a # directly
    // before an exclamation mark lexes as the start of an error constant.
    m_pDoc->SetString(ScAddress(7, 0, 0), u"=SUM((A1#)!A1:C2)"_ustr);
    CPPUNIT_ASSERT_EQUAL(30.0, m_pDoc->GetValue(ScAddress(7, 0, 0)));

    // The range operator spans the spill range and C1, which is A1:C3, so B2 comes in.
    m_pDoc->SetString(ScAddress(6, 1, 0), u"=SUM(A1#:C1)"_ustr);
    CPPUNIT_ASSERT_EQUAL(72.0, m_pDoc->GetValue(ScAddress(6, 1, 0)));
    // The parentheses keep the left operand apart from the spill range, because C1:A1 on its
    // own lexes as a single reference instead of two operands of the range operator.
    m_pDoc->SetString(ScAddress(7, 1, 0), u"=SUM((C1):A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(ScAddress(7, 1, 0)));
    CPPUNIT_ASSERT_EQUAL(72.0, m_pDoc->GetValue(ScAddress(7, 1, 0)));

    // The union operator keeps the parts apart, so B2 stays out.
    m_pDoc->SetString(ScAddress(6, 2, 0), u"=SUM(A1#~C1)"_ustr);
    CPPUNIT_ASSERT_EQUAL(65.0, m_pDoc->GetValue(ScAddress(6, 2, 0)));
    m_pDoc->SetString(ScAddress(7, 2, 0), u"=SUM(C1~A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(65.0, m_pDoc->GetValue(ScAddress(7, 2, 0)));

    // With a third part the union operator extends a list it already built, which is a
    // separate code path, so check that the spill range gets there too.
    m_pDoc->SetString(ScAddress(6, 3, 0), u"=SUM(C1~B2~A1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(72.0, m_pDoc->GetValue(ScAddress(6, 3, 0)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOperatorFormulaStringRoundtrip)
{
    // The # operator round-trips through GetFormula across several
    // common shapes: standalone, inside SUM/AVERAGE, and on both
    // operands of a binary expression.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    m_pDoc->SetString(ScAddress(0, 0, 0), u"=A2#"_ustr);
    CPPUNIT_ASSERT_EQUAL(u"=A2#"_ustr, m_pDoc->GetFormula(0, 0, 0));

    m_pDoc->SetString(ScAddress(0, 1, 0), u"=SUM(B1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(u"=SUM(B1#)"_ustr, m_pDoc->GetFormula(0, 1, 0));

    m_pDoc->SetString(ScAddress(0, 2, 0), u"=AVERAGE(C5#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(u"=AVERAGE(C5#)"_ustr, m_pDoc->GetFormula(0, 2, 0));

    m_pDoc->SetString(ScAddress(0, 3, 0), u"=MAX(D1#)+MIN(D1#)"_ustr);
    CPPUNIT_ASSERT_EQUAL(u"=MAX(D1#)+MIN(D1#)"_ustr, m_pDoc->GetFormula(0, 3, 0));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledFormulaKeepsItsResultWhenRecalculated)
{
    // ROW, COLUMN and RAND give one value in a spilling formula, on every calculation. In a fixed
    // array formula they fill its whole range instead.
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 0, aMark, u"=SEQUENCE(3)+ROW()"_ustr, nullptr,
                                formula::FormulaGrammar::GRAM_DEFAULT,
                                /*bDynamicArrayMaster=*/true);
    m_pDoc->InsertMatrixFormula(1, 0, 1, 0, aMark, u"=SEQUENCE(1;3)+COLUMN()"_ustr, nullptr,
                                formula::FormulaGrammar::GRAM_DEFAULT,
                                /*bDynamicArrayMaster=*/true);
    m_pDoc->InsertMatrixFormula(0, 4, 0, 4, aMark, u"=SEQUENCE(1;3)*0+RAND()"_ustr, nullptr,
                                formula::FormulaGrammar::GRAM_DEFAULT,
                                /*bDynamicArrayMaster=*/true);

    for (int nCalculation = 0; nCalculation < 2; ++nCalculation)
    {
        if (nCalculation > 0)
            m_pDoc->CalcAll();
        // Reading the first cell of a spilling formula calculates it and spills the result.
        CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(ScAddress(0, 0, 0)));
        CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(ScAddress(0, 1, 0)));
        CPPUNIT_ASSERT_EQUAL(4.0, m_pDoc->GetValue(ScAddress(0, 2, 0)));

        CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(ScAddress(1, 0, 0)));
        CPPUNIT_ASSERT_EQUAL(4.0, m_pDoc->GetValue(ScAddress(2, 0, 0)));
        CPPUNIT_ASSERT_EQUAL(5.0, m_pDoc->GetValue(ScAddress(3, 0, 0)));

        // One random number goes to every cell of the result.
        const double fRandom = m_pDoc->GetValue(ScAddress(0, 4, 0));
        CPPUNIT_ASSERT_EQUAL(fRandom, m_pDoc->GetValue(ScAddress(1, 4, 0)));
        CPPUNIT_ASSERT_EQUAL(fRandom, m_pDoc->GetValue(ScAddress(2, 4, 0)));
    }

    m_pDoc->DeleteTab(0);
}

namespace
{
// Enter rFormula at rPos as a formula eligible to promote to a dynamic-array master.
ScFormulaCell* insertEligibleFormula(ScDocument& rDoc, const ScAddress& rPos,
                                     const OUString& rFormula)
{
    ScCompiler aComp(rDoc, rPos, rDoc.GetGrammar(), false, false);
    auto pCell = new ScFormulaCell(rDoc, rPos, aComp.CompileString(rFormula));
    pCell->SetAutoDynamicArrayEligible(true);
    rDoc.SetFormulaCell(rPos, pCell);
    return pCell;
}
}

// Error cases: error operands
// Combining a 3x1 spill with a one-cell error should yield a 3x1 error matrix for every
// elementwise operator in either order, across collapsed masters, plain formulas, static
// 1x1 arrays, and NA().
CPPUNIT_TEST_FIXTURE(TestSpilledRange, testDynamicArrayErrorOperandKeepsSpillSize)
{
    const ScAddress aC1(2, 0, 0);
    const ScAddress aH1(7, 0, 0);
    sc::AutoCalcSwitch aACSwitchOff(*m_pDoc, false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    // Use #N/A because an operator's own #DIV/0! or a power identity cannot produce it.
    // E1:E3 holds 1 and 0, and G2 is empty.
    m_pDoc->SetValue(ScAddress(0, 0, 0), 1.0);
    m_pDoc->SetValue(ScAddress(0, 1, 0), 0.0);
    m_pDoc->SetValue(ScAddress(0, 2, 0), 30.0);
    m_pDoc->SetValue(ScAddress(6, 0, 0), 1.0);
    m_pDoc->SetValue(ScAddress(6, 2, 0), 0.0);

    // C1 is a master collapsed to a 1x1 #N/A, H1 a plain formula, I1 a static 1x1 array,
    // and E1 a 3x1 spill.
    insertEligibleFormula(*m_pDoc, aC1, u"=IF(B1;A1:A3;NA())"_ustr);
    insertEligibleFormula(*m_pDoc, ScAddress(4, 0, 0), u"=A1:A3"_ustr);
    m_pDoc->SetString(aH1, u"=NA()"_ustr);
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(8, 0, 8, 0, aMark, u"=NA()"_ustr);

    {
        sc::AutoCalcSwitch aACSwitchOn(*m_pDoc, true);
        m_pDoc->CalcAll();
    }
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aC1)->IsDynamicArrayMaster());
    CPPUNIT_ASSERT(!m_pDoc->GetFormulaCell(aH1)->IsDynamicArrayMaster());

    static constexpr std::u16string_view aOperators[] = { u"+", u"-", u"*", u"/",
                                                          u"^", u"&", u"=", u"<" };
    static constexpr std::u16string_view aErrors[] = { u"C1#", u"H1#", u"I1#", u"C1", u"NA()" };
    SCCOL nCol = 10;
    std::vector<ScAddress> aMasters;
    for (const auto& rOperator : aOperators)
    {
        const OUString aOperator(rOperator);
        for (const auto& rError : aErrors)
        {
            const OUString aError(rError);
            aMasters.emplace_back(nCol++, 0, 0);
            insertEligibleFormula(*m_pDoc, aMasters.back(), u"=E1# " + aOperator + u" " + aError);
            aMasters.emplace_back(nCol++, 0, 0);
            insertEligibleFormula(*m_pDoc, aMasters.back(),
                                  u"=" + aError + u" " + aOperator + u" E1#");
        }
    }
    // Test plain ranges beside the error below rows 1-3 to avoid implicit intersection.
    // G2 is empty.
    for (const auto& rOperator : { u"/"_ustr, u"^"_ustr, u"+"_ustr })
    {
        for (const auto& rRange : { u"E1:E3"_ustr, u"G1:G3"_ustr })
        {
            aMasters.emplace_back(nCol++, 4, 0);
            insertEligibleFormula(*m_pDoc, aMasters.back(),
                                  u"=" + rRange + u" " + rOperator + u" C1#");
            aMasters.emplace_back(nCol++, 4, 0);
            insertEligibleFormula(*m_pDoc, aMasters.back(), u"=C1# " + rOperator + u" " + rRange);
        }
    }

    // A plain cell is not an array formula: an error inside an array parameter still ends it.
    const ScAddress aK7(10, 6, 0);
    m_pDoc->SetString(aK7, u"=ROWS(TRANSPOSE(A1:A3+NA()))"_ustr);

    {
        sc::AutoCalcSwitch aACSwitchOn(*m_pDoc, true);
        m_pDoc->CalcAll();
    }

    for (const ScAddress& rMaster : aMasters)
    {
        ScFormulaCell* pCell = m_pDoc->GetFormulaCell(rMaster);
        CPPUNIT_ASSERT(pCell);
        const OString aFormula = pCell->GetFormula().toUtf8();
        SCCOL nCols = 0;
        SCROW nRows = 0;
        pCell->GetMatColsRows(nCols, nRows);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(aFormula.getStr(), static_cast<SCCOL>(1), nCols);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(aFormula.getStr(), static_cast<SCROW>(3), nRows);
        for (SCROW nRow = 0; nRow < 3; ++nRow)
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                aFormula.getStr(), FormulaError::NotAvailable,
                m_pDoc->GetErrCode(ScAddress(rMaster.Col(), rMaster.Row() + nRow, 0)));
    }
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, m_pDoc->GetErrCode(aK7));

    m_pDoc->DeleteTab(0);
}

// A pending #BUSY! one-cell error beside a matrix operand should end the array formula
// with one #BUSY! instead of spreading over the matrix.
CPPUNIT_TEST_FIXTURE(TestSpilledRange, testBusyErrorOperandEndsArrayFormula)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    m_pDoc->SetValue(ScAddress(0, 0, 0), 1.0);
    m_pDoc->SetValue(ScAddress(0, 1, 0), 0.0);
    m_pDoc->SetValue(ScAddress(0, 2, 0), 30.0);

    // Give B5 a pending result.
    const ScAddress aB5(1, 4, 0);
    m_pDoc->SetString(aB5, u"=1"_ustr);
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aB5));
    ScFormulaCell* pB5 = m_pDoc->GetFormulaCell(aB5);
    CPPUNIT_ASSERT(pB5);
    pB5->SetResultError(FormulaError::Busy);

    const ScAddress aD5(3, 4, 0);
    ScFormulaCell* pD5 = insertEligibleFormula(*m_pDoc, aD5, u"=B5#+A1:A3"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aD5));
    CPPUNIT_ASSERT(!pD5->GetMatrix());
    SCCOL nCols = 0;
    SCROW nRows = 0;
    pD5->GetMatColsRows(nCols, nRows);
    CPPUNIT_ASSERT_EQUAL(static_cast<SCCOL>(1), nCols);
    CPPUNIT_ASSERT_EQUAL(static_cast<SCROW>(1), nRows);

    m_pDoc->DeleteTab(0);
}

// Division and power should return an error operand unchanged, checking the first
// operand first rather than producing #DIV/0!, #NUM!, or a power identity.
CPPUNIT_TEST_FIXTURE(TestSpilledRange, testDivPowerErrorOperand)
{
    const double fError = CreateDoubleError(FormulaError::NotAvailable);
    const double fOther = CreateDoubleError(FormulaError::NoRef);

    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, GetDoubleErrorValue(sc::div(fError, 2.0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, GetDoubleErrorValue(sc::div(fError, 0.0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, GetDoubleErrorValue(sc::div(2.0, fError)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, GetDoubleErrorValue(sc::div(0.0, fError)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, GetDoubleErrorValue(sc::div(fError, fOther)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::DivisionByZero, GetDoubleErrorValue(sc::div(1.0, 0.0)));
    CPPUNIT_ASSERT_EQUAL(0.5, sc::div(1.0, 2.0));

    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable,
                         GetDoubleErrorValue(sc::power(fError, 0.0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable,
                         GetDoubleErrorValue(sc::power(1.0, fError)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable,
                         GetDoubleErrorValue(sc::power(-2.0, fError)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable,
                         GetDoubleErrorValue(sc::power(fError, fOther)));
    CPPUNIT_ASSERT_EQUAL(8.0, sc::power(2.0, 3.0));

    // A quiet NaN without an error code should decode as #NUM!, including for power identities.
    const double fNaN = std::numeric_limits<double>::quiet_NaN();
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalFPOperation,
                         GetDoubleErrorValue(sc::power(fNaN, 2.0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalFPOperation,
                         GetDoubleErrorValue(sc::power(fNaN, 0.0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalFPOperation,
                         GetDoubleErrorValue(sc::power(1.0, fNaN)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalFPOperation, GetDoubleErrorValue(sc::div(fNaN, 2.0)));
}

// Scalar / and ^ with two error cells should give the left cell's error. With one
// error cell on the right they should give that error.
CPPUNIT_TEST_FIXTURE(TestSpilledRange, testScalarDivPowerLeftErrorOperandWins)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aB1(1, 0, 0);
    // A1 is #N/A and B1 is #REF!, which neither / nor ^ produces.
    m_pDoc->SetString(aA1, u"=NA()"_ustr);
    m_pDoc->SetString(aB1, u"=Z1#"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(aB1));

    const ScAddress aC1(2, 0, 0);
    const ScAddress aC2(2, 1, 0);
    const ScAddress aC3(2, 2, 0);
    const ScAddress aC4(2, 3, 0);
    m_pDoc->SetString(aC1, u"=A1/B1"_ustr);
    m_pDoc->SetString(aC2, u"=A1^B1"_ustr);
    m_pDoc->SetString(aC3, u"=2/B1"_ustr);
    m_pDoc->SetString(aC4, u"=2^B1"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, m_pDoc->GetErrCode(aC1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, m_pDoc->GetErrCode(aC2));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(aC3));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(aC4));

    m_pDoc->DeleteTab(0);
}

// Error elements in a matrix operand should remain unchanged under / and ^ instead of
// becoming #DIV/0! or 1.
CPPUNIT_TEST_FIXTURE(TestSpilledRange, testMatrixElementErrorThroughDivPower)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    m_pDoc->SetString(ScAddress(0, 0, 0), u"=NA()"_ustr);
    m_pDoc->SetValue(ScAddress(0, 1, 0), 2.0);
    m_pDoc->SetValue(ScAddress(0, 2, 0), 3.0);
    m_pDoc->SetValue(ScAddress(1, 0, 0), 0.0);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 0.0);
    m_pDoc->SetValue(ScAddress(1, 2, 0), 0.0);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(2, 0, 2, 2, aMark, u"=A1:A3/0"_ustr);
    m_pDoc->InsertMatrixFormula(3, 0, 3, 2, aMark, u"=A1:A3^0"_ustr);
    m_pDoc->InsertMatrixFormula(4, 0, 4, 2, aMark, u"=A1:A3^B1:B3"_ustr);

    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, m_pDoc->GetErrCode(ScAddress(2, 0, 0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::DivisionByZero, m_pDoc->GetErrCode(ScAddress(2, 1, 0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::DivisionByZero, m_pDoc->GetErrCode(ScAddress(2, 2, 0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, m_pDoc->GetErrCode(ScAddress(3, 0, 0)));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(3, 1, 0)));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(3, 2, 0)));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, m_pDoc->GetErrCode(ScAddress(4, 0, 0)));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(4, 1, 0)));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(4, 2, 0)));

    m_pDoc->DeleteTab(0);
}

// An error element in a matrix comparison should affect only that element in either
// operand order, leaving other elements compared normally.
CPPUNIT_TEST_FIXTURE(TestSpilledRange, testMatrixCompareErrorElementStaysInPlace)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    m_pDoc->SetValue(ScAddress(0, 0, 0), 1.0);
    m_pDoc->SetString(ScAddress(0, 1, 0), u"=NA()"_ustr);
    m_pDoc->SetValue(ScAddress(0, 2, 0), 3.0);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(2, 0, 2, 2, aMark, u"=A1:A3>2"_ustr);
    m_pDoc->InsertMatrixFormula(3, 0, 3, 2, aMark, u"=2<A1:A3"_ustr);

    for (SCCOL nCol = 2; nCol <= 3; ++nCol)
    {
        CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(ScAddress(nCol, 0, 0)));
        CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(ScAddress(nCol, 0, 0)));
        CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable,
                             m_pDoc->GetErrCode(ScAddress(nCol, 1, 0)));
        CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(ScAddress(nCol, 2, 0)));
        CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(ScAddress(nCol, 2, 0)));
    }

    m_pDoc->DeleteTab(0);
}

// A one-cell error read beside a matrix-valued sibling expression should spread over
// the matrix.
CPPUNIT_TEST_FIXTURE(TestSpilledRange, testSpilledRangeOneCellErrorMatrixOperand)
{
    sc::AutoCalcSwitch aACSwitchOff(*m_pDoc, false);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    m_pDoc->SetValue(ScAddress(0, 0, 0), 10.0);
    m_pDoc->SetValue(ScAddress(0, 1, 0), 20.0);
    m_pDoc->SetValue(ScAddress(0, 2, 0), 30.0);
    m_pDoc->SetValue(ScAddress(1, 0, 0), 0.0);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 1.0);
    m_pDoc->SetValue(ScAddress(2, 0, 0), 1.0);
    m_pDoc->SetValue(ScAddress(2, 1, 0), 2.0);
    m_pDoc->SetValue(ScAddress(2, 2, 0), 3.0);

    const ScAddress aE1(4, 0, 0);
    insertEligibleFormula(*m_pDoc, aE1, u"=IF(B1;A1:A3;NA())"_ustr);

    {
        sc::AutoCalcSwitch aACSwitchOn(*m_pDoc, true);
        m_pDoc->CalcAll();
    }
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, m_pDoc->GetErrCode(aE1));

    // Enter below C1:C3 to avoid implicit intersection.
    const ScAddress aK5(10, 4, 0);
    const ScAddress aM5(12, 4, 0);
    const ScAddress aO5(14, 4, 0);
    const ScAddress aQ5(16, 4, 0);
    insertEligibleFormula(*m_pDoc, aK5, u"=E1#+C1:C3*2"_ustr);
    insertEligibleFormula(*m_pDoc, aM5, u"=E1#+SORT(C1:C3)"_ustr);
    insertEligibleFormula(*m_pDoc, aO5, u"=E1#+IF(B2;C1:C3;C1:C3)"_ustr);
    insertEligibleFormula(*m_pDoc, aQ5, u"=IF(B2;E1#;0)+C1:C3"_ustr);
    {
        sc::AutoCalcSwitch aACSwitchOn(*m_pDoc, true);
        m_pDoc->CalcAll();
    }

    for (const ScAddress& rMaster : { aK5, aM5, aO5, aQ5 })
    {
        ScFormulaCell* pCell = m_pDoc->GetFormulaCell(rMaster);
        CPPUNIT_ASSERT(pCell);
        const OString aFormula = pCell->GetFormula().toUtf8();
        SCCOL nCols = 0;
        SCROW nRows = 0;
        pCell->GetMatColsRows(nCols, nRows);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(aFormula.getStr(), static_cast<SCCOL>(1), nCols);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(aFormula.getStr(), static_cast<SCROW>(3), nRows);
        for (SCROW nRow = 0; nRow < 3; ++nRow)
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                aFormula.getStr(), FormulaError::NotAvailable,
                m_pDoc->GetErrCode(ScAddress(rMaster.Col(), rMaster.Row() + nRow, 0)));
    }

    m_pDoc->DeleteTab(0);
}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
