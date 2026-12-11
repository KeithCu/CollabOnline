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
#include <scopetools.hxx>
#include <formulacell.hxx>
#include <global.hxx>
#include <scitems.hxx>
#include <addincol.hxx>
#include <token.hxx>
#include <rangeseq.hxx>

#include <svl/intitem.hxx>
#include <svl/numformat.hxx>
#include <svl/zforlist.hxx>
#include <sfx2/docfile.hxx>
#include <cppuhelper/factory.hxx>
#include <cppuhelper/implbase.hxx>
#include <cppuhelper/weak.hxx>
#include <rtl/ref.hxx>
#include <tools/color.hxx>
#include <vcl/bitmap.hxx>
#include <vcl/graph.hxx>
#include <com/sun/star/container/XNameAccess.hpp>
#include <com/sun/star/graphic/GraphicType.hpp>
#include <com/sun/star/graphic/XGraphic.hpp>
#include <com/sun/star/graphic/XGraphicMapper.hpp>
#include <com/sun/star/lang/Locale.hpp>
#include <com/sun/star/lang/XServiceName.hpp>
#include <com/sun/star/sheet/XAddIn.hpp>

using namespace formula;

namespace
{
// Create a one-pixel image filled with rColor.
Graphic createImage(const Color& rColor)
{
    Bitmap aBitmap(Size(1, 1), vcl::PixelFormat::N24_BPP);
    aBitmap.Erase(rColor);
    return Graphic(aBitmap);
}

// Assign rImage as the result of the formula cell at rPos.
void setImageResult(ScDocument& rDoc, const ScAddress& rPos, const Graphic& rImage)
{
    ScFormulaCell* pCell = rDoc.GetFormulaCell(rPos);
    CPPUNIT_ASSERT(pCell);
    const formula::FormulaConstTokenRef xImage(new ScImageToken(rImage));
    pCell->SetResultToken(xImage.get());
}

// Enter =1 at rPos, evaluate it to clear dirty state, and replace its result with rImage.
void setImageFormula(ScDocument& rDoc, const ScAddress& rPos,
                     const Graphic& rImage = createImage(COL_LIGHTRED))
{
    rDoc.SetString(rPos, u"=1"_ustr);
    CPPUNIT_ASSERT_EQUAL(1.0, rDoc.GetValue(rPos));
    setImageResult(rDoc, rPos, rImage);
}

// Put the key 1 in A1 and an image formula in B1. VLOOKUP(1;A1:B1;2;0) then hands B1's image
// itself, not a reference to B1, to the function around it.
void setLookupKeyAndImage(ScDocument& rDoc)
{
    rDoc.SetValue(ScAddress(0, 0, 0), 1.0);
    setImageFormula(rDoc, ScAddress(1, 0, 0));
}

// Stub XGraphic with no graphic content Calc can read.
class ForeignGraphic : public cppu::WeakImplHelper<css::graphic::XGraphic>
{
public:
    sal_Int8 getType() override { return css::graphic::GraphicType::EMPTY; }
};

constexpr OUString aImageAddInService = u"sc.qa.ImageAddIn"_ustr;

// Test add-in whose getByName and findGraphic return an image and hasByName returns false.
class ImageAddIn
    : public cppu::WeakImplHelper<css::sheet::XAddIn, css::lang::XServiceName,
                                  css::container::XNameAccess, css::graphic::XGraphicMapper>
{
public:
    // XAddIn
    OUString getProgrammaticFuntionName(const OUString& rDisplayName) override
    {
        return rDisplayName;
    }
    OUString getDisplayFunctionName(const OUString& rProgrammaticName) override
    {
        return rProgrammaticName;
    }
    OUString getFunctionDescription(const OUString&) override { return OUString(); }
    OUString getDisplayArgumentName(const OUString&, sal_Int32) override
    {
        return OUString();
    }
    OUString getArgumentDescription(const OUString&, sal_Int32) override
    {
        return OUString();
    }
    OUString getProgrammaticCategoryName(const OUString&) override
    {
        return u"Add-In"_ustr;
    }
    OUString getDisplayCategoryName(const OUString&) override { return u"Add-In"_ustr; }

    // XLocalizable
    void setLocale(const css::lang::Locale&) override {}
    css::lang::Locale getLocale() override { return css::lang::Locale(); }

    // XServiceName
    OUString getServiceName() override { return aImageAddInService; }

    // XNameAccess
    cpo::uno::Any getByName(const OUString&) override
    {
        return cpo::uno::Any(createImage(COL_LIGHTRED).GetXGraphic());
    }
    cpo::uno::Sequence<OUString> getElementNames() override { return {}; }
    bool hasByName(const OUString&) override { return false; }

    // XElementAccess
    cpo::uno::Type getElementType() override
    {
        return cppu::UnoType<css::graphic::XGraphic>::get();
    }
    bool hasElements() override { return false; }

    // XGraphicMapper: returns XGraphic directly rather than Any
    cpo::uno::Reference<css::graphic::XGraphic> findGraphic(const OUString&) override
    {
        return createImage(COL_LIGHTRED).GetXGraphic();
    }
    void putGraphic(const OUString&, const cpo::uno::Reference<css::graphic::XGraphic>&) override {}
};

cpo::uno::Reference<cpo::uno::XInterface>
createImageAddIn(const cpo::uno::Reference<cpo::uno::XComponentContext>&)
{
    return cppu::getXWeak(new ImageAddIn);
}
}

class TestImageResult : public ScUcalcTestBase
{
};

// Image result cells, references, and sharing

// An image formula result should report as an image with no numeric value, text, or error.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResult)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    const Graphic aImage = createImage(COL_LIGHTRED);
    setImageFormula(*m_pDoc, aA1, aImage);

    ScFormulaCell* pA1 = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT(pA1->GetCellResultType() == formula::svImage);
    CPPUNIT_ASSERT(!pA1->IsValue());
    CPPUNIT_ASSERT(!pA1->IsString());
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, pA1->GetErrCode());
    CPPUNIT_ASSERT(pA1->GetGraphic());
    CPPUNIT_ASSERT(pA1->GetGraphic()->operator==(aImage));

    m_pDoc->DeleteTab(0);
}

// An image result cell should format as empty text, even with a text number format.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultHasNoCellText)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    setImageFormula(*m_pDoc, aA1);

    CPPUNIT_ASSERT_EQUAL(OUString(), m_pDoc->GetString(aA1));

    // Apply a text number format to both cells, with plain text in B1 as a control.
    const ScAddress aB1(1, 0, 0);
    sal_Int32 nCheckPos = 0;
    SvNumFormatType eType = SvNumFormatType::ALL;
    sal_uInt32 nFormat = 0;
    OUString aCode(u";;;\"Img: \"@"_ustr);
    m_pDoc->GetFormatTable()->PutEntry(aCode, nCheckPos, eType, nFormat);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), nCheckPos);
    m_pDoc->ApplyAttr(0, 0, 0, SfxUInt32Item(ATTR_VALUE_FORMAT, nFormat));
    m_pDoc->ApplyAttr(1, 0, 0, SfxUInt32Item(ATTR_VALUE_FORMAT, nFormat));
    m_pDoc->SetString(aB1, u"x"_ustr);
    CPPUNIT_ASSERT_EQUAL(u"Img: x"_ustr, m_pDoc->GetString(aB1));
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA1)->GetCellResultType() == formula::svImage);
    CPPUNIT_ASSERT_EQUAL(OUString(), m_pDoc->GetString(aA1));

    m_pDoc->DeleteTab(0);
}

// A formula referencing an image cell should evaluate to the same shared image.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultThroughReference)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    const Graphic aImage = createImage(COL_LIGHTRED);
    setImageFormula(*m_pDoc, aA1, aImage);

    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetString(aB1, u"=A1"_ustr);
    ScFormulaCell* pB1 = m_pDoc->GetFormulaCell(aB1);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, pB1->GetErrCode());
    CPPUNIT_ASSERT(pB1->GetCellResultType() == formula::svImage);
    CPPUNIT_ASSERT(pB1->GetGraphic());
    CPPUNIT_ASSERT(pB1->GetGraphic()->operator==(aImage));

    // B1 should share A1's image token rather than copying it.
    ScFormulaCell* pA1 = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT_EQUAL(pA1->GetRawResultToken().get(), pB1->GetRawResultToken().get());

    m_pDoc->DeleteTab(0);
}

// Implicit intersection with @ on a range should preserve an image result.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultThroughSingleValueOperator)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    const Graphic aImage = createImage(COL_LIGHTRED);
    setImageFormula(*m_pDoc, aA1, aImage);
    m_pDoc->SetValue(ScAddress(0, 1, 0), 2.0);
    m_pDoc->SetString(ScAddress(1, 0, 0), u"x"_ustr);
    m_pDoc->SetValue(ScAddress(1, 1, 0), 3.0);

    // Control: @ on B1:B2 picks the text or number in the matching row.
    const ScAddress aC1(2, 0, 0);
    const ScAddress aC2(2, 1, 0);
    m_pDoc->SetString(aC1, u"=@(B1:B2)"_ustr);
    m_pDoc->SetString(aC2, u"=@(B1:B2)"_ustr);
    CPPUNIT_ASSERT_EQUAL(u"x"_ustr, m_pDoc->GetString(aC1));
    CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(aC2));

    // @ on A1:A2 should return the image from A1.
    const ScAddress aD1(3, 0, 0);
    m_pDoc->SetString(aD1, u"=@(A1:A2)"_ustr);
    ScFormulaCell* pD1 = m_pDoc->GetFormulaCell(aD1);
    CPPUNIT_ASSERT(pD1);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, pD1->GetErrCode());
    CPPUNIT_ASSERT(pD1->GetCellResultType() == formula::svImage);
    CPPUNIT_ASSERT(pD1->GetGraphic()->operator==(aImage));

    // Single-cell @ and a plain range reference in row 1 should also return the image.
    const ScAddress aE1(4, 0, 0);
    m_pDoc->SetString(aE1, u"=@A1"_ustr);
    ScFormulaCell* pE1 = m_pDoc->GetFormulaCell(aE1);
    CPPUNIT_ASSERT(pE1);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, pE1->GetErrCode());
    CPPUNIT_ASSERT(pE1->GetCellResultType() == formula::svImage);
    CPPUNIT_ASSERT(pE1->GetGraphic()->operator==(aImage));
    const ScAddress aF1(5, 0, 0);
    m_pDoc->SetString(aF1, u"=A1:A2"_ustr);
    ScFormulaCell* pF1 = m_pDoc->GetFormulaCell(aF1);
    CPPUNIT_ASSERT(pF1);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, pF1->GetErrCode());
    CPPUNIT_ASSERT(pF1->GetCellResultType() == formula::svImage);
    CPPUNIT_ASSERT(pF1->GetGraphic()->operator==(aImage));

    m_pDoc->DeleteTab(0);
}

// A matrix formula should store an image as its upper-left result and replace it on recalc.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultInMatrixFormula)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    // Enter a 1x1 array formula {=1} in A1 and assign an image result.
    const ScAddress aA1(0, 0, 0);
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(0, 0, 0, 0, aMark, u"=1"_ustr);
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aA1));

    const Graphic aImage = createImage(COL_LIGHTRED);
    setImageResult(*m_pDoc, aA1, aImage);
    ScFormulaCell* pA1 = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT_EQUAL(formula::svMatrixCell, pA1->GetResultToken()->GetType());
    CPPUNIT_ASSERT(pA1->GetCellResultType() == formula::svImage);
    CPPUNIT_ASSERT(pA1->GetGraphic());
    CPPUNIT_ASSERT(pA1->GetGraphic()->operator==(aImage));

    // Recalculate A1 after clearing its changed flag to replace the image in place.
    pA1->SetChanged(false);
    pA1->SetDirtyVar();
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(pA1->GetCellResultType() != formula::svImage);

    m_pDoc->DeleteTab(0);
}

// Copying a formula cell with an image result should share the image without duplicating it.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultCopySharesImage)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    setImageFormula(*m_pDoc, aA1);
    ScFormulaCell* pA1 = m_pDoc->GetFormulaCell(aA1);

    const ScAddress aB1(1, 0, 0);
    ScFormulaCell aCopy(*pA1, *m_pDoc, aB1);
    CPPUNIT_ASSERT(aCopy.GetCellResultType() == formula::svImage);
    CPPUNIT_ASSERT_EQUAL(pA1->GetRawResultToken().get(), aCopy.GetRawResultToken().get());

    m_pDoc->DeleteTab(0);
}

// Type predicates, aggregates, and queries

// ISTEXT should return false and ISNONTEXT true for an image cell.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultIsNotText)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    setImageFormula(*m_pDoc, aA1);

    const ScAddress aB1(1, 0, 0);
    const ScAddress aC1(2, 0, 0);
    const ScAddress aD1(3, 0, 0);
    const ScAddress aE1(4, 0, 0);
    m_pDoc->SetString(aD1, u"x"_ustr);
    m_pDoc->SetString(aB1, u"=ISTEXT(A1)"_ustr);
    m_pDoc->SetString(aC1, u"=ISNONTEXT(A1)"_ustr);
    m_pDoc->SetString(aE1, u"=ISTEXT(D1)"_ustr);
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(aB1));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aC1));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aE1));

    m_pDoc->DeleteTab(0);
}

// TYPE should return 128 for a direct image value and 8 for a reference to an image cell.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultInTYPE)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    setLookupKeyAndImage(*m_pDoc);

    // 128 is Excel's TYPE value for compound data.
    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetString(aC1, u"=TYPE(VLOOKUP(1;A1:B1;2;0))"_ustr);
    CPPUNIT_ASSERT_EQUAL(128.0, m_pDoc->GetValue(aC1));

    // A reference to any non-error formula cell returns 8.
    const ScAddress aC2(2, 1, 0);
    m_pDoc->SetString(aC2, u"=TYPE(B1)"_ustr);
    CPPUNIT_ASSERT_EQUAL(8.0, m_pDoc->GetValue(aC2));

    m_pDoc->DeleteTab(0);
}

// SUM and COUNT should skip an image cell in a reference or range.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultThroughReferenceSkippedInSumAndCount)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetValue(aA2, 2.0);
    setImageFormula(*m_pDoc, aA1);

    const ScAddress aB1(1, 0, 0);
    const ScAddress aB2(1, 1, 0);
    const ScAddress aB3(1, 2, 0);
    const ScAddress aB4(1, 3, 0);
    m_pDoc->SetString(aB1, u"=SUM(A1)"_ustr);
    m_pDoc->SetString(aB2, u"=COUNT(A1)"_ustr);
    m_pDoc->SetString(aB3, u"=SUM(A1:A2)"_ustr);
    m_pDoc->SetString(aB4, u"=COUNT(A1:A2)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(aB1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB2));
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(aB2));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB3));
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aB3));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB4));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aB4));

    m_pDoc->DeleteTab(0);
}

// A direct image argument should be skipped by COUNT and counted by COUNTA.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultDirectInCount)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetValue(aA1, 1.0);
    setImageFormula(*m_pDoc, aB1);

    const ScAddress aC1(2, 0, 0);
    const ScAddress aC2(2, 1, 0);
    m_pDoc->SetString(aC1, u"=COUNT(VLOOKUP(1;A1:B1;2;0))"_ustr);
    m_pDoc->SetString(aC2, u"=COUNTA(VLOOKUP(1;A1:B1;2;0))"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aC1));
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(aC1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aC2));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aC2));

    m_pDoc->DeleteTab(0);
}

// Ascending MATCH should treat an image in the middle of a range like text, not as 0.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultInSortedRangeMatch)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    // Control in B1:B3 has text in the middle, which sorts above numbers.
    m_pDoc->SetValue(ScAddress(0, 0, 0), -1.0);
    setImageFormula(*m_pDoc, ScAddress(0, 1, 0));
    m_pDoc->SetValue(ScAddress(0, 2, 0), 1.0);
    m_pDoc->SetValue(ScAddress(1, 0, 0), -1.0);
    m_pDoc->SetString(ScAddress(1, 1, 0), u"x"_ustr);
    m_pDoc->SetValue(ScAddress(1, 2, 0), 1.0);

    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetString(aC1, u"=MATCH(0.5;B1:B3;1)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aC1));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aC1));

    // An image in A2 should produce the same match position as text.
    const ScAddress aC2(2, 1, 0);
    m_pDoc->SetString(aC2, u"=MATCH(0.5;A1:A3;1)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aC2));
    CPPUNIT_ASSERT_EQUAL(m_pDoc->GetValue(aC1), m_pDoc->GetValue(aC2));

    m_pDoc->DeleteTab(0);
}

// Add-in graphic results

// An add-in call should hold a graphic result until it is taken. A number result should clear it.
CPPUNIT_TEST_FIXTURE(TestImageResult, testAddInCallGraphicResult)
{
    // The call needs no registered add-in function.
    ScUnoAddInCall aCall(*m_pDoc, *ScGlobal::GetAddInCollection(), u"no.such.function"_ustr, 0);

    const Graphic aImage = createImage(COL_LIGHTRED);
    aCall.SetResult(cpo::uno::Any(aImage.GetXGraphic()));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, aCall.GetErrCode());
    CPPUNIT_ASSERT(aCall.HasGraphic());
    CPPUNIT_ASSERT(!aCall.HasString());
    CPPUNIT_ASSERT(aCall.TakeGraphic().operator==(aImage));
    CPPUNIT_ASSERT(!aCall.HasGraphic());

    // Setting a new image stores it again, and a numeric result clears it.
    aCall.SetResult(cpo::uno::Any(aImage.GetXGraphic()));
    CPPUNIT_ASSERT(aCall.HasGraphic());
    aCall.SetResult(cpo::uno::Any(2.0));
    CPPUNIT_ASSERT(!aCall.HasGraphic());
    CPPUNIT_ASSERT_EQUAL(2.0, aCall.GetValue());
}

// Error cases: references, conversions, and scalar functions

// Arithmetic and comparison on an image reference should return Err:504, and text
// concatenation should return Err:502, the errors these operations give by default.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultThroughReferenceWhereValueExpected)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    // Enable empty-string-as-zero to prove the image is not treated as an empty string.
    ScCalcConfig aConfig;
    aConfig.mbEmptyStringAsZero = true;
    m_pDoc->SetCalcConfig(aConfig);

    const ScAddress aA1(0, 0, 0);
    setImageFormula(*m_pDoc, aA1);

    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetString(aB1, u"=A1+1"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalParameter, m_pDoc->GetErrCode(aB1));

    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetString(aC1, u"=A1&\"x\""_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalArgument, m_pDoc->GetErrCode(aC1));

    const ScAddress aD1(3, 0, 0);
    m_pDoc->SetString(aD1, u"=A1=1"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalParameter, m_pDoc->GetErrCode(aD1));

    m_pDoc->DeleteTab(0);
}

// An external reference to an image cell should evaluate to #VALUE!.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultThroughExternalReference)
{
    // Create an external document with an image result in Data.A1.
    ScDocShellRef xExtDocSh = new ScDocShell;
    const OUString aExtDocName(u"file:///extdata.fake"_ustr);
    SfxMedium* pMed = new SfxMedium(aExtDocName, StreamMode::STD_READWRITE);
    xExtDocSh->DoLoad(pMed);
    CPPUNIT_ASSERT(findLoadedDocShellByName(aExtDocName) != nullptr);
    ScDocument& rExtDoc = xExtDocSh->GetDocument();
    {
        sc::AutoCalcSwitch aExtACSwitch(rExtDoc, true);
        rExtDoc.InsertTab(0, u"Data"_ustr);
        setImageFormula(rExtDoc, ScAddress(0, 0, 0));
    }

    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Test"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"='file:///extdata.fake'#Data.A1"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));

    xExtDocSh->DoClose();
    m_pDoc->DeleteTab(0);
}

// Error cases: ranges and array formulas

// Reading an image cell through an array range formula should yield #VALUE!.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultThroughRangeAsArray)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    setImageFormula(*m_pDoc, aA1);

    const ScAddress aB1(1, 0, 0);
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(1, 0, 1, 0, aMark, u"=A1:A1"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aB1));

    m_pDoc->DeleteTab(0);
}

// Error cases: direct image tokens in functions and operators

// A direct image argument to SUM should return #VALUE!.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultDirectInSum)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    setLookupKeyAndImage(*m_pDoc);

    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetString(aC1, u"=SUM(VLOOKUP(1;A1:B1;2;0))"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aC1));

    m_pDoc->DeleteTab(0);
}

// A direct image as the SUMIFS or AVERAGEIFS value range should return Err:504.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultDirectInSumIfsValueRange)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    setLookupKeyAndImage(*m_pDoc);

    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetString(aC1, u"=SUMIFS(VLOOKUP(1;A1:B1;2;0);A1:A1;1)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalParameter, m_pDoc->GetErrCode(aC1));

    const ScAddress aC2(2, 1, 0);
    m_pDoc->SetString(aC2, u"=AVERAGEIFS(VLOOKUP(1;A1:B1;2;0);A1:A1;1)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalParameter, m_pDoc->GetErrCode(aC2));

    m_pDoc->DeleteTab(0);
}

// Error cases: add-in arguments and static resolution

// An add-in numeric array argument containing an image should return Err:504.
CPPUNIT_TEST_FIXTURE(TestImageResult, testImageResultInAddInRangeArgumentIsValueError)
{
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Sheet1"_ustr);

    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    setImageFormula(*m_pDoc, aA1);
    m_pDoc->SetValue(aA2, 2.0);
    m_pDoc->SetValue(ScAddress(2, 0, 0), 40000.0);
    m_pDoc->SetValue(ScAddress(2, 1, 0), 40100.0);

    // Control: numeric range C1:C2 is a valid double array.
    cpo::uno::Any aControl;
    CPPUNIT_ASSERT(ScRangeToSequence::FillDoubleArray(
        aControl, *m_pDoc, ScRange(ScAddress(2, 0, 0), ScAddress(2, 1, 0))));

    // XNPV receives A1:A2 with an image and should return Err:504.
    const ScAddress aD1(3, 0, 0);
    m_pDoc->SetString(aD1, u"=XNPV(0.1;A1:A2;C1:C2)"_ustr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalParameter, m_pDoc->GetErrCode(aD1));

    m_pDoc->DeleteTab(0);
}

// Error cases: invalid add-in graphic results

// An add-in returning an unknown interface, empty graphic, or null graphic should produce #VALUE!.
CPPUNIT_TEST_FIXTURE(TestImageResult, testAddInCallForeignGraphicResult)
{
    ScUnoAddInCall aCall(*m_pDoc, *ScGlobal::GetAddInCollection(), u"no.such.function"_ustr, 0);

    // Unknown UNO interface.
    const cpo::uno::Reference<cpo::uno::XInterface> xObject(new cppu::OWeakObject);
    aCall.SetResult(cpo::uno::Any(xObject));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, aCall.GetErrCode());
    CPPUNIT_ASSERT(!aCall.HasGraphic());

    // Graphic with no readable content.
    const cpo::uno::Reference<css::graphic::XGraphic> xForeign(new ForeignGraphic);
    aCall.SetResult(cpo::uno::Any(xForeign));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, aCall.GetErrCode());
    CPPUNIT_ASSERT(!aCall.HasGraphic());

    // Null graphic reference.
    const cpo::uno::Reference<css::graphic::XGraphic> xNull(Graphic().GetXGraphic());
    CPPUNIT_ASSERT(!xNull.is());
    aCall.SetResult(cpo::uno::Any(xNull));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, aCall.GetErrCode());
    CPPUNIT_ASSERT(!aCall.HasGraphic());
}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
