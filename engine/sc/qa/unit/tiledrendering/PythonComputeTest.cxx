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

// View tests for =PY() image results. They run only on Linux with Python compute enabled.

#include <sctiledrenderingtest.hxx>

#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include <com/sun/star/beans/PropertyAttribute.hpp>
#include <com/sun/star/beans/XPropertyContainer.hpp>
#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/document/XDocumentProperties.hpp>
#include <com/sun/star/document/XDocumentPropertiesSupplier.hpp>

#include <bridge.h>
#include <comphelper/servicehelper.hxx>
#include <sfx2/bindings.hxx>
#include <sfx2/viewfrm.hxx>
#include <svl/stritem.hxx>
#include <tools/color.hxx>
#include <tools/json_writer.hxx>
#include <vcl/BitmapReadAccess.hxx>
#include <vcl/scheduler.hxx>
#include <vcl/svapp.hxx>
#include <vcl/virdev.hxx>

#include <docsh.hxx>
#include <document.hxx>
#include <docuno.hxx>
#include <formulacell.hxx>
#include <sc.hrc>
#include <sctestviewcallback.hxx>
#include <tabvwsh.hxx>
#include <viewdata.hxx>

using namespace com::sun::star;

namespace
{
// Tile size in twips at which one column or row fills a 256-pixel tile.
constexpr sal_uInt16 kTileTwips = 2667;

// 1x1 opaque red and blue PNG images.
constexpr std::string_view kPngRedB64
    = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAA"
      "DUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==";
constexpr std::string_view kPngBlueB64
    = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAA"
      "DUlEQVR4nGNgYPj/HwADAgH/5ncLrgAAAABJRU5ErkJggg==";

// Enable =PY() request queueing for the duration of a test.
struct PythonComputeScope
{
    PythonComputeScope() { setenv("COOL_PYTHON_COMPUTE", "1", 1); }
    ~PythonComputeScope()
    {
        pythoncompute_reset_for_tests();
        unsetenv("COOL_PYTHON_COMPUTE");
        unsetenv("COOL_PYTHON_COMPUTE_SESSION");
    }
};

int takeId(void* pUserData, const pythoncompute_request* pRequest)
{
    static_cast<std::string*>(pUserData)->assign(pRequest->id, pRequest->idLen);
    return 1;
}

// Answer the queued request with an ok reply carrying the base64 image aImage.
void answerWithImage(std::string_view aImage)
{
    std::string aId;
    {
        SolarMutexReleaser aReleaser; // take_requests runs without Solar
        CPPUNIT_ASSERT_EQUAL(1, pythoncompute_take_requests(takeId, &aId));
    }
    tools::JsonWriter aWriter;
    aWriter.put("id", aId);
    aWriter.put("status", "ok");
    {
        auto aImages = aWriter.startArray("images");
        auto aEntry = aWriter.startStruct();
        aWriter.put("format", "png");
        aWriter.put("data_b64", aImage);
    }
    const OString aReply = aWriter.finishAndGetAsOString();
    SolarMutexReleaser aReleaser; // complete takes Solar itself
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_complete(aReply.getStr(), aReply.getLength()));
}

// Answer the one queued =PY() request with fResult.
bool answerValueRequest(double fResult)
{
    std::string aId;
    int nEmits = 0;
    {
        SolarMutexReleaser aReleaser;
        nEmits = pythoncompute_take_requests(takeId, &aId);
    }
    if (nEmits != 1)
        return false;
    tools::JsonWriter aWriter;
    aWriter.put("id", aId);
    aWriter.put("status", "ok");
    aWriter.put("result", fResult);
    const OString aReply = aWriter.finishAndGetAsOString();
    SolarMutexReleaser aReleaser;
    return pythoncompute_complete(aReply.getStr(), aReply.getLength()) == 1;
}

// Get the color at the middle of B2's tile, when columns A and B and rows 1 and 2
// fill a tile each.
Color middleOfB2(ScModelObj& rModelObj)
{
    constexpr int nTileSize = 256;
    std::vector<unsigned char> aPixmap(nTileSize * nTileSize * 4, 0);
    ScopedVclPtrInstance<VirtualDevice> xDevice(DeviceFormat::WITHOUT_ALPHA);
    xDevice->SetBackground(Wallpaper(COL_TRANSPARENT));
    xDevice->SetOutputSizePixelScaleOffsetAndKitBuffer(Size(nTileSize, nTileSize), 1.0, Point(),
                                                       aPixmap.data());
    rModelObj.paintTile(*xDevice, nTileSize, nTileSize, kTileTwips, kTileTwips, kTileTwips,
                        kTileTwips);
    xDevice->EnableMapMode(false);
    const Bitmap aTile = xDevice->GetBitmap(Point(0, 0), Size(nTileSize, nTileSize));
    BitmapScopedReadAccess pTile(aTile);
    CPPUNIT_ASSERT(pTile);
    return Color(pTile->GetPixel(nTileSize / 2, nTileSize / 2));
}
} // namespace

// A =PY() image result should invalidate tiles and paint the image in its cell.
// A later result should invalidate again and replace the image.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testPythonComputeImageInvalidatesTile)
{
    PythonComputeScope aScope;
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();
    ScTestViewCallback aView;

    // Size A1:B2 to one tile per cell and enter a =PY() formula in B2.
    for (SCCOL nCol = 0; nCol < 2; ++nCol)
        rDoc.SetColWidth(nCol, 0, kTileTwips);
    rDoc.SetRowHeightRange(0, 1, 0, kTileTwips);
    rDoc.SetManualHeight(0, 1, 0, true);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aB2(1, 1, 0);
    rDoc.SetValue(aA1, 1.0);
    rDoc.SetString(aB2, u"=PY(\"plot\";A1)"_ustr);
    rDoc.CalcAll();
    Scheduler::ProcessEventsToIdle();

    // Deliver the red image and repaint B2.
    aView.m_bInvalidateTiles = false;
    answerWithImage(kPngRedB64);
    Scheduler::ProcessEventsToIdle();
    CPPUNIT_ASSERT(aView.m_bInvalidateTiles);
    CPPUNIT_ASSERT_EQUAL(COL_LIGHTRED, middleOfB2(*pModelObj));

    // Update A1 and deliver a blue image to replace the red one.
    rDoc.SetValue(aA1, 2.0);
    rDoc.CalcAll();
    Scheduler::ProcessEventsToIdle();
    aView.m_bInvalidateTiles = false;
    answerWithImage(kPngBlueB64);
    Scheduler::ProcessEventsToIdle();
    CPPUNIT_ASSERT(aView.m_bInvalidateTiles);
    CPPUNIT_ASSERT_EQUAL(COL_LIGHTBLUE, middleOfB2(*pModelObj));
}

// Saving and reloading as ODS or XLSX should keep the PythonSharedSession and
// PythonInitScript properties, including line breaks in the script, and leave the =PY()
// formula text unchanged.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testPythonSharedSessionPropertyRoundTrip)
{
    createDoc("empty.ods");
    const auto getDoc = [this]() -> ScDocument& {
        ScModelObj* pModelObj = comphelper::getFromUnoTunnel<ScModelObj>(mxComponent);
        CPPUNIT_ASSERT(pModelObj);
        return *pModelObj->GetDocument();
    };
    getDoc().SetString(ScAddress(0, 0, 0), u"=PY(\"result=1\")"_ustr);
    // Without a compute kit, =PY() evaluates to #BLOCKED! immediately.
    CPPUNIT_ASSERT_EQUAL(u"#BLOCKED!"_ustr, getDoc().GetString(ScAddress(0, 0, 0)));

    // Enable the shared session property and an init script on the document.
    const OUString aScript = u"import math\nk = 2"_ustr;
    cpo::uno::Reference<document::XDocumentPropertiesSupplier> xSupplier(mxComponent,
                                                                         cpo::uno::UNO_QUERY_THROW);
    const cpo::uno::Reference<beans::XPropertyContainer> xUserProps
        = xSupplier->getDocumentProperties()->getUserDefinedProperties();
    xUserProps->addProperty(u"PythonSharedSession"_ustr, beans::PropertyAttribute::REMOVABLE,
                            cpo::uno::Any(true));
    xUserProps->addProperty(u"PythonInitScript"_ustr, beans::PropertyAttribute::REMOVABLE,
                            cpo::uno::Any(aScript));

    // Verify that PythonSharedSession survived reload as boolean true and PythonInitScript with
    // its text unchanged.
    const auto checkProperty = [this, &aScript]() {
        cpo::uno::Reference<document::XDocumentPropertiesSupplier> xReloaded(
            mxComponent, cpo::uno::UNO_QUERY_THROW);
        cpo::uno::Reference<beans::XPropertySet> xUser(
            xReloaded->getDocumentProperties()->getUserDefinedProperties(),
            cpo::uno::UNO_QUERY_THROW);
        const cpo::uno::Any aValue = xUser->getPropertyValue(u"PythonSharedSession"_ustr);
        CPPUNIT_ASSERT_EQUAL(cpo::uno::TypeClass_BOOLEAN, aValue.getValueTypeClass());
        CPPUNIT_ASSERT(aValue.get<bool>());
        OUString aReloaded;
        CPPUNIT_ASSERT(xUser->getPropertyValue(u"PythonInitScript"_ustr) >>= aReloaded);
        CPPUNIT_ASSERT_EQUAL(aScript, aReloaded);
    };

    // ODS should preserve both properties and the formula text.
    saveAndReload(TestFilter::ODS);
    checkProperty();
    CPPUNIT_ASSERT_EQUAL(u"=PY(\"result=1\")"_ustr, getDoc().GetFormula(0, 0, 0));
    CPPUNIT_ASSERT_EQUAL(u"#BLOCKED!"_ustr, getDoc().GetString(ScAddress(0, 0, 0)));

    // XLSX should preserve both properties as well.
    saveAndReload(TestFilter::XLSX);
    checkProperty();
}

// Resetting the Python session should recalculate the document's =PY() cells
// and mark them pending again.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testPythonResetSessionCommandRerunsPythonCells)
{
    PythonComputeScope aScope;
    setenv("COOL_PYTHON_COMPUTE_SESSION", "document", 1);
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScDocument& rDoc = *pModelObj->GetDocument();
    cpo::uno::Reference<document::XDocumentPropertiesSupplier> xSupplier(mxComponent,
                                                                         cpo::uno::UNO_QUERY_THROW);
    xSupplier->getDocumentProperties()->getUserDefinedProperties()->addProperty(
        u"PythonSharedSession"_ustr, beans::PropertyAttribute::REMOVABLE, cpo::uno::Any(true));

    // Evaluate A1 once in the shared session.
    const ScAddress aA1(0, 0, 0);
    rDoc.SetString(aA1, u"=PY(\"result=1\")"_ustr);
    rDoc.CalcAll();
    CPPUNIT_ASSERT(answerValueRequest(1.0));
    rDoc.CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"1"_ustr, rDoc.GetString(aA1));

    // Reset the shared session and dispatch the reset command to queue a rerun.
    pythoncompute_session_reset();
    dispatchCommand(mxComponent, u".uno:ResetPythonSession"_ustr, {});
    std::string aId;
    int nEmits = 0;
    {
        SolarMutexReleaser aReleaser;
        nEmits = pythoncompute_take_requests(takeId, &aId);
    }
    CPPUNIT_ASSERT_EQUAL(1, nEmits);
    // Draining the rerun should mark A1 #BUSY!.
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, rDoc.GetString(aA1));
}

namespace
{
// Moves the cursor of rView from B1 to rPos and returns the error state the view is sent.
boost::property_tree::ptree selectCell(ScTabViewShell& rView, ScTestViewCallback& rCallback,
                                       const ScAddress& rPos)
{
    rView.SetCursor(1, 0);
    Scheduler::ProcessEventsToIdle();
    rCallback.m_aStateChanges.erase("CellFormulaError");
    rView.SetCursor(rPos.Col(), rPos.Row());
    Scheduler::ProcessEventsToIdle();
    const auto it = rCallback.m_aStateChanges.find("CellFormulaError");
    CPPUNIT_ASSERT(it != rCallback.m_aStateChanges.end());
    return it->second.get_child("state");
}

// The text the status bar of rView shows for its cell cursor or selection.
OUString statusText(ScTabViewShell& rView)
{
    std::unique_ptr<SfxPoolItem> pState;
    rView.GetViewFrame().GetBindings().QueryState(SID_TABLE_CELL, pState);
    const auto* pText = dynamic_cast<const SfxStringItem*>(pState.get());
    CPPUNIT_ASSERT(pText);
    return pText->GetValue();
}
}

// Error cases: error detail in error help and status bar
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testPythonErrorDetailForSelectedCell)
{
    // The error help and the status bar of a view on a failed =PY() cell show the first line of
    // the reason the service replied, and the error help its traceback.
    PythonComputeScope aScope;
    createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScTabViewShell* pView = pViewData->GetViewShell();
    CPPUNIT_ASSERT(pView);
    ScDocument& rDoc = pViewData->GetDocument();
    const ScAddress aA1(0, 0, 0);
    rDoc.SetString(aA1, u"=PY(\"result = 1/0\")"_ustr);
    rDoc.CalcAll();

    // The service replies with an error of two lines and a traceback.
    std::string aId;
    {
        SolarMutexReleaser aReleaser;
        CPPUNIT_ASSERT_EQUAL(1, pythoncompute_take_requests(takeId, &aId));
    }
    tools::JsonWriter aWriter;
    aWriter.put("id", aId);
    aWriter.put("status", "error");
    aWriter.put("error", "ZeroDivisionError: division by zero\nline 1");
    aWriter.put("traceback", "Traceback (most recent call last):\n  x = 1 / 0\n");
    const OString aReply = aWriter.finishAndGetAsOString();
    {
        SolarMutexReleaser aReleaser;
        CPPUNIT_ASSERT_EQUAL(1, pythoncompute_complete(aReply.getStr(), aReply.getLength()));
    }
    rDoc.CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, rDoc.GetFormulaCell(aA1)->GetErrCode());

    ScTestViewCallback aView;
    const boost::property_tree::ptree aState = selectCell(*pView, aView, aA1);
    CPPUNIT_ASSERT_EQUAL(std::string("#VALUE!"), aState.get<std::string>("error"));
    CPPUNIT_ASSERT_EQUAL(std::string("ZeroDivisionError: division by zero"),
                         aState.get<std::string>("errorDescription"));
    CPPUNIT_ASSERT_EQUAL(std::string("Traceback (most recent call last):\n  x = 1 / 0\n"),
                         aState.get<std::string>("details"));
    const OUString aStatus = statusText(*pView);
    CPPUNIT_ASSERT(aStatus.startsWith("#VALUE!"));
    CPPUNIT_ASSERT(aStatus.endsWith("ZeroDivisionError: division by zero"));
}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
