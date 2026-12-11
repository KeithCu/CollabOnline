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

#include <bridge.h>
#include <tools/color.hxx>
#include <tools/json_writer.hxx>
#include <vcl/BitmapReadAccess.hxx>
#include <vcl/scheduler.hxx>
#include <vcl/svapp.hxx>
#include <vcl/virdev.hxx>

#include <docsh.hxx>
#include <document.hxx>
#include <docuno.hxx>
#include <sctestviewcallback.hxx>
#include <viewdata.hxx>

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

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
