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

// Tests for drawing formula image results in tiles, thumbnails, PDF pages, and vector content.

#include <sctiledrenderingtest.hxx>

#include <cmath>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/property_tree/json_parser.hpp>

#include <comphelper/propertyvalue.hxx>
#include <comphelper/scopeguard.hxx>
#include <sfx2/kit/ParsedCommand.hxx>
#include <svl/style.hxx>
#include <svx/svdograf.hxx>
#include <svx/svdpage.hxx>
#include <svx/xbtmpit.hxx>
#include <svx/xfillit0.hxx>
#include <tools/color.hxx>
#include <tools/json_writer.hxx>
#include <tools/stream.hxx>
#include <vcl/BitmapReadAccess.hxx>
#include <vcl/BitmapWriteAccess.hxx>
#include <vcl/GraphicObject.hxx>
#include <vcl/bitmap.hxx>
#include <vcl/filter/PDFiumLibrary.hxx>
#include <vcl/gdimtf.hxx>
#include <vcl/graph.hxx>
#include <vcl/virdev.hxx>

#include <attrib.hxx>
#include <docfunc.hxx>
#include <docsh.hxx>
#include <document.hxx>
#include <docuno.hxx>
#include <drwlayer.hxx>
#include <formulacell.hxx>
#include <rangelst.hxx>
#include <tabprotection.hxx>
#include <tabvwsh.hxx>
#include <token.hxx>
#include <VectorContent.hxx>
#include <viewdata.hxx>

namespace
{
// Cell width and height in twips that fill one 256x256 tile at about 144% zoom.
constexpr sal_uInt16 kTileTwips = 2667;

// Full 256x256 tile bounds in pixels.
constexpr tools::Rectangle kWholeTile(Point(0, 0), Point(255, 255));

// Primary test image color, distinct from grid lines, backgrounds, and text.
constexpr Color kImageColor(0x20, 0xC0, 0x40);

// Right-half color for two-tone orientation test images.
constexpr Color kImageRightColor(0xC0, 0x20, 0x40);

// Paint a 256x256 tile covering nWidth by nHeight twips from nX, nY.
Bitmap paintTwips(ScModelObj& rModelObj, int nX, int nY, int nWidth, int nHeight)
{
    constexpr int nTileSize = 256;
    std::vector<unsigned char> aPixmap(nTileSize * nTileSize * 4, 0);
    ScopedVclPtrInstance<VirtualDevice> xDevice(DeviceFormat::WITHOUT_ALPHA);
    xDevice->SetBackground(Wallpaper(COL_TRANSPARENT));
    xDevice->SetOutputSizePixelScaleOffsetAndKitBuffer(Size(nTileSize, nTileSize), 1.0, Point(),
                                                       aPixmap.data());
    rModelObj.paintTile(*xDevice, nTileSize, nTileSize, nX, nY, nWidth, nHeight);
    xDevice->EnableMapMode(false);
    return xDevice->GetBitmap(Point(0, 0), Size(nTileSize, nTileSize));
}

// Paint the tile covering B2 when columns A-B and rows 1-2 each fill one tile.
Bitmap paintTileOfB2(ScModelObj& rModelObj)
{
    return paintTwips(rModelObj, kTileTwips, kTileTwips, kTileTwips, kTileTwips);
}

// Test whether rTile contains rColor anywhere inside rArea.
bool hasImageColor(const Bitmap& rTile, const tools::Rectangle& rArea,
                   const Color& rColor = kImageColor)
{
    BitmapScopedReadAccess pTile(rTile);
    for (tools::Long nY = rArea.Top(); nY <= rArea.Bottom(); ++nY)
        for (tools::Long nX = rArea.Left(); nX <= rArea.Right(); ++nX)
            if (Color(pTile->GetPixel(nY, nX)) == rColor)
                return true;
    return false;
}

// Test whether rTile has any dark pixel inside rArea.
bool hasInk(const Bitmap& rTile, const tools::Rectangle& rArea)
{
    BitmapScopedReadAccess pTile(rTile);
    for (tools::Long nY = rArea.Top(); nY <= rArea.Bottom(); ++nY)
        for (tools::Long nX = rArea.Left(); nX <= rArea.Right(); ++nX)
            if (Color(pTile->GetPixel(nY, nX)).GetLuminance() < 128)
                return true;
    return false;
}

// Get the color of pixel nX, nY in rTile.
Color pixelAt(const Bitmap& rTile, tools::Long nX, tools::Long nY)
{
    BitmapScopedReadAccess pTile(rTile);
    return Color(pTile->GetPixel(nY, nX));
}

// Size columns 0..nLast and rows 0..nLast to fill one tile each.
void setTileCells(ScDocument& rDoc, SCCOL nLast)
{
    for (SCCOL nCol = 0; nCol <= nLast; ++nCol)
        rDoc.SetColWidth(nCol, 0, kTileTwips);
    rDoc.SetRowHeightRange(0, nLast, 0, kTileTwips);
    rDoc.SetManualHeight(0, nLast, 0, true);
}

// Give the calculated formula cell at rPos a solid kImageColor image of nWidth x nHeight pixels.
void setImageResult(ScDocument& rDoc, const ScAddress& rPos, tools::Long nWidth,
                    tools::Long nHeight)
{
    Bitmap aBitmap(Size(nWidth, nHeight), vcl::PixelFormat::N24_BPP);
    aBitmap.Erase(kImageColor);
    ScFormulaCell* pCell = rDoc.GetFormulaCell(rPos);
    CPPUNIT_ASSERT(pCell);
    const formula::FormulaConstTokenRef xImage(new ScImageToken(Graphic(aBitmap)));
    pCell->SetResultToken(xImage.get());
    CPPUNIT_ASSERT(pCell->GetCellResultType() == formula::svImage);
}

// Put a calculated =1 formula at rPos and attach rGraphic as its image result.
// Because =1 has no cell references, later edits keep the image until CalcAll or SetDirty.
void setImageCell(ScDocument& rDoc, const ScAddress& rPos, const Graphic& rGraphic)
{
    rDoc.SetString(rPos, u"=1"_ustr);
    rDoc.CalcAll();
    ScFormulaCell* pCell = rDoc.GetFormulaCell(rPos);
    CPPUNIT_ASSERT(pCell);
    const formula::FormulaConstTokenRef xImage(new ScImageToken(rGraphic));
    pCell->SetResultToken(xImage.get());
    CPPUNIT_ASSERT(pCell->GetCellResultType() == formula::svImage);
}

// Set an nWidth x nHeight solid kImageColor image result at rPos.
void setImageCell(ScDocument& rDoc, const ScAddress& rPos, tools::Long nWidth = 1,
                  tools::Long nHeight = 1)
{
    Bitmap aBitmap(Size(nWidth, nHeight), vcl::PixelFormat::N24_BPP);
    aBitmap.Erase(kImageColor);
    setImageCell(rDoc, rPos, Graphic(aBitmap));
}

// Set a 64x64 image at rPos with kImageColor on the left half and kImageRightColor on the right.
void setHalvesImageCell(ScDocument& rDoc, const ScAddress& rPos)
{
    Bitmap aBitmap(Size(64, 64), vcl::PixelFormat::N24_BPP);
    {
        BitmapScopedWriteAccess pAccess(aBitmap);
        pAccess->Erase(kImageColor);
        pAccess->SetFillColor(kImageRightColor);
        pAccess->FillRect(tools::Rectangle(Point(32, 0), Size(32, 64)));
    }
    setImageCell(rDoc, rPos, Graphic(aBitmap));
}

// Paint a 4x4 tile of 64 px cells on a right-to-left sheet with a two-tone image in B2.
// Tiles are mirrored back to document order, putting B2 at pixels 64..127 on both axes.
Bitmap paintRightToLeftHalvesTile(ScModelObj& rModelObj, ScDocument& rDoc)
{
    rDoc.SetLayoutRTL(0, true);
    setTileCells(rDoc, 3);
    const ScAddress aB2(1, 1, 0);
    setHalvesImageCell(rDoc, aB2);
    return paintTwips(rModelObj, 0, 0, 4 * kTileTwips, 4 * kTileTwips);
}

// Insert a row break before row 3, put a value in A3 to keep page 2 non-empty, and export to PDF.
void exportTwoPagePdf(ScDocument& rDoc,
                      const cpo::uno::Reference<css::lang::XComponent>& xComponent,
                      const OUString& rURL, SvMemoryStream& rPdf)
{
    rDoc.SetRowBreak(2, 0, /*bPage*/ false, /*bManual*/ true);
    const ScAddress aA3(0, 2, 0);
    rDoc.SetValue(aA3, 1.0);

    cpo::uno::Sequence<css::beans::PropertyValue> aArgs{
        comphelper::makePropertyValue(u"SynchronMode"_ustr, true),
        comphelper::makePropertyValue(u"URL"_ustr, rURL)
    };
    unotest::MacrosTest::dispatchCommand(xComponent, u".uno:ExportDirectToPDF"_ustr, aArgs);

    SvFileStream aPdfFile(rURL, StreamMode::READ);
    rPdf.WriteStream(aPdfFile);
}

// Render page nPage of rDocument onto white at 96 DPI.
Bitmap renderPdfPage(vcl::pdf::PDFium& rPdfium, vcl::pdf::PDFiumDocument& rDocument, int nPage)
{
    std::unique_ptr<vcl::pdf::PDFiumPage> pPage = rDocument.openPage(nPage);
    CPPUNIT_ASSERT(pPage);
    int nWidth = static_cast<int>(std::round(pPage->getWidth() * 96.0 / 72.0));
    int nHeight = static_cast<int>(std::round(pPage->getHeight() * 96.0 / 72.0));
    std::unique_ptr<vcl::pdf::PDFiumBitmap> pBitmap
        = rPdfium.createBitmap(nWidth, nHeight, /*nAlpha*/ 1);
    CPPUNIT_ASSERT(pBitmap);
    pBitmap->fillRect(0, 0, nWidth, nHeight, 0xFFFFFFFF);
    pBitmap->renderPageBitmap(&rDocument, pPage.get(), 0, 0, nWidth, nHeight);
    return pBitmap->createBitmapFromBuffer();
}

// Test whether rows nTop..nBottom of rPage contain kImageColor.
bool pageRowsHaveImageColor(const Bitmap& rPage, tools::Long nTop, tools::Long nBottom)
{
    BitmapScopedReadAccess pPage(rPage);
    for (tools::Long nY = nTop; nY <= nBottom; ++nY)
        for (tools::Long nX = 0; nX < pPage->Width(); ++nX)
            if (Color(pPage->GetPixel(nY, nX)).IsRGBEqual(kImageColor))
                return true;
    return false;
}

// Test whether rPos still holds an image formula result.
bool isImageCell(ScDocument& rDoc, const ScAddress& rPos)
{
    ScFormulaCell* pCell = rDoc.GetFormulaCell(rPos);
    return pCell && pCell->GetGraphic();
}

// Request vector primitives for the comma-separated block list svBlocks on sheet nTab.
boost::property_tree::ptree requestBlocks(ScModelObj& rModelObj, std::string_view svBlocks,
                                          SCTAB nTab = 0)
{
    tools::JsonWriter aWriter;
    const OString aCommand = OString::Concat(".uno:VectorPrimitives?partid=")
                             + rModelObj.GetDocument()->GetTabGuid(nTab).getString()
                             + "&mode=-1&blocks=" + svBlocks;
    rModelObj.getCommandValues(aWriter, KitParsedCommand::parse(aCommand));
    std::stringstream aStream(aWriter.finishAndGetAsStdString());
    boost::property_tree::ptree aTree;
    boost::property_tree::read_json(aStream, aTree);
    return aTree;
}

// Request vector primitives for block 0:0 on sheet 0.
boost::property_tree::ptree requestFirstBlock(ScModelObj& rModelObj)
{
    return requestBlocks(rModelObj, "0:0");
}

// Test whether requesting rChecksum from the vector cache returns a graphic without an error.
bool isGraphicHeld(ScModelObj& rModelObj, const std::string& rChecksum)
{
    const std::string aAnswer
        = rModelObj.getVectorResource(".uno:VectorRenderingGraphics?checksum=" + rChecksum);
    std::stringstream aHeaderStream(aAnswer.substr(0, aAnswer.find('\n')));
    boost::property_tree::ptree aHeader;
    boost::property_tree::read_json(aHeaderStream, aHeader);
    const auto oError = aHeader.get_optional<std::string>("error");
    if (!oError)
        return true;
    // A missing graphic reports "notfound", distinct from an encode error on a held graphic.
    CPPUNIT_ASSERT_EQUAL(std::string("notfound"), *oError);
    return false;
}

// Collect every "checksum" field in rTree, at any depth, into rChecksums.
void collectChecksums(const boost::property_tree::ptree& rTree, std::set<std::string>& rChecksums)
{
    for (const auto& [rKey, rChild] : rTree)
    {
        if (rKey == "checksum")
            rChecksums.insert(rChild.get_value<std::string>());
        collectChecksums(rChild, rChecksums);
    }
}

// Collect graphic checksums named by drawing objects in cell blocks of rResponse.
std::set<std::string> drawingChecksums(const boost::property_tree::ptree& rResponse)
{
    std::set<std::string> aChecksums;
    for (const auto& rObject : rResponse.get_child("objects"))
    {
        if (rObject.second.get<std::string>("kind") != "cells")
            continue;
        if (auto oDrawings = rObject.second.get_child_optional("objects"))
            collectChecksums(*oDrawings, aChecksums);
    }
    return aChecksums;
}

// Collect all primitives from rLayer on nRow across every cell block in rResponse in paint order.
std::vector<boost::property_tree::ptree>
layerOfRow(const boost::property_tree::ptree& rResponse, int nRow, const std::string& rLayer)
{
    std::vector<boost::property_tree::ptree> aPrimitives;
    for (const auto& rObject : rResponse.get_child("objects"))
    {
        if (rObject.second.get<std::string>("kind") != "cells")
            continue;
        for (const auto& rRow : rObject.second.get_child("rows"))
        {
            if (rRow.second.get<int>("row") != nRow)
                continue;
            if (auto oLayer = rRow.second.get_child_optional("content.layers." + rLayer))
                for (const auto& rPrimitive : *oLayer)
                    aPrimitives.push_back(rPrimitive.second);
        }
    }
    return aPrimitives;
}

// Collect all graphic primitives from the extras layer on nRow in rResponse.
std::vector<boost::property_tree::ptree>
extrasGraphicsOfRow(const boost::property_tree::ptree& rResponse, int nRow)
{
    std::vector<boost::property_tree::ptree> aGraphics;
    for (const boost::property_tree::ptree& rPrimitive : layerOfRow(rResponse, nRow, "extras"))
    {
        if (rPrimitive.get<std::string>("type") == "graphic")
            aGraphics.push_back(rPrimitive);
    }
    return aGraphics;
}

// Insert a second sheet with a 1x1 image in B2, request its first block, and return the cached
// image checksum.
std::string heldImageOfSecondSheet(ScModelObj& rModelObj, ScDocShell& rDocShell)
{
    CPPUNIT_ASSERT(rDocShell.GetDocFunc().InsertTable(1, u"Second"_ustr, false, true));
    const ScAddress aSecondB2(1, 1, 1);
    setImageCell(rDocShell.GetDocument(), aSecondB2);
    const std::vector<boost::property_tree::ptree> aGraphics
        = extrasGraphicsOfRow(requestBlocks(rModelObj, "0:0", 1), aSecondB2.Row());
    CPPUNIT_ASSERT_EQUAL(size_t(1), aGraphics.size());
    const std::string aImage = aGraphics[0].get<std::string>("checksum");
    CPPUNIT_ASSERT(isGraphicHeld(rModelObj, aImage));
    return aImage;
}

// Set B2 to a 1x1 through nLast x 1 image in turn, requesting the first block after each update,
// and return the row-2 image checksums.
std::vector<std::string> checksumsOfChangingB2(ScModelObj& rModelObj, ScDocShell& rDocShell,
                                               tools::Long nLast)
{
    ScDocument& rDoc = rDocShell.GetDocument();
    const ScAddress aB2(1, 1, 0);
    std::vector<std::string> aChecksums;
    for (tools::Long nWidth = 1; nWidth <= nLast; ++nWidth)
    {
        setImageCell(rDoc, aB2, nWidth, 1);
        rDocShell.PostPaint(ScRange(aB2), PaintPartFlags::Grid, SC_PF_TESTMERGE);
        const std::vector<boost::property_tree::ptree> aGraphics
            = extrasGraphicsOfRow(requestFirstBlock(rModelObj), aB2.Row());
        CPPUNIT_ASSERT_EQUAL(size_t(1), aGraphics.size());
        aChecksums.push_back(aGraphics[0].get<std::string>("checksum"));
    }
    return aChecksums;
}

// Insert a 5x5 picture over A1 in block 0:0 in a color that no cell image uses.
rtl::Reference<SdrGrafObj> insertPictureOverA1(ScDocument& rDoc, ScDocShell& rDocShell)
{
    rDoc.InitDrawLayer(&rDocShell);
    ScDrawLayer* pDrawLayer = rDoc.GetDrawLayer();
    CPPUNIT_ASSERT(pDrawLayer);
    SdrPage* pPage = pDrawLayer->GetPage(0);
    CPPUNIT_ASSERT(pPage);
    Bitmap aBitmap(Size(5, 5), vcl::PixelFormat::N24_BPP);
    aBitmap.Erase(COL_LIGHTBLUE);
    rtl::Reference<SdrGrafObj> xPicture = new SdrGrafObj(
        *pDrawLayer, Graphic(aBitmap), tools::Rectangle(Point(0, 0), Size(500, 500)));
    pPage->InsertObject(xPicture.get());
    return xPicture;
}

// Request the first block and return the cached graphic checksum of its single picture.
std::string heldPictureChecksum(ScModelObj& rModelObj)
{
    const std::set<std::string> aPictureChecksums = drawingChecksums(requestFirstBlock(rModelObj));
    CPPUNIT_ASSERT_EQUAL(size_t(1), aPictureChecksums.size());
    const std::string aPicture = *aPictureChecksums.begin();
    CPPUNIT_ASSERT(isGraphicHeld(rModelObj, aPicture));
    return aPicture;
}

// Read a cell-relative [cell, offset] JSON pair.
std::pair<int, double> cellPosition(const boost::property_tree::ptree& rPosition)
{
    std::vector<double> aValues;
    for (const auto& rValue : rPosition)
        aValues.push_back(rValue.second.get_value<double>());
    CPPUNIT_ASSERT_EQUAL(size_t(2), aValues.size());
    return { int(aValues[0]), aValues[1] };
}

// Check that a cell-relative [cell, offset] JSON pair equals nCell and fOffset.
void assertCellPosition(const boost::property_tree::ptree& rPosition, int nCell, double fOffset)
{
    const std::pair<int, double> aPosition = cellPosition(rPosition);
    CPPUNIT_ASSERT_EQUAL(nCell, aPosition.first);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(fOffset, aPosition.second, 0.01);
}

// Read the elements of JSON array rName on rPrimitive into a vector.
std::vector<boost::property_tree::ptree> arrayOf(const boost::property_tree::ptree& rPrimitive,
                                                 const std::string& rName)
{
    std::vector<boost::property_tree::ptree> aValues;
    for (const auto& rValue : rPrimitive.get_child(rName))
        aValues.push_back(rValue.second);
    return aValues;
}
} // namespace

// Drawing in a tile

// A tile should draw a formula cell's image result inside the cell without creating a draw object.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellDrawnInTile)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    setTileCells(rDoc, 1);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2);

    const Bitmap aTile = paintTileOfB2(*pModelObj);
    CPPUNIT_ASSERT_EQUAL(kImageColor, pixelAt(aTile, 128, 128));

    ScDrawLayer* pDrawLayer = rDoc.GetDrawLayer();
    CPPUNIT_ASSERT(!pDrawLayer || pDrawLayer->GetPage(0)->GetObjCount() == 0);
}

// An image result should keep its aspect ratio and center inside the cell.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellKeepsAspect)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    setTileCells(rDoc, 1);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2, 10, 1);

    // A 10:1 image in a 255x255 interior is 25 px tall, leaving top and bottom bands empty.
    const Bitmap aTile = paintTileOfB2(*pModelObj);
    CPPUNIT_ASSERT_EQUAL(kImageColor, pixelAt(aTile, 128, 128));
    CPPUNIT_ASSERT(!hasImageColor(aTile, tools::Rectangle(Point(4, 4), Point(251, 100))));
    CPPUNIT_ASSERT(!hasImageColor(aTile, tools::Rectangle(Point(4, 156), Point(251, 251))));
}

// Merged cells

// A tile showing only the last cell of a merged range should draw its portion of the image.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellMergedOriginOutOfView)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    setTileCells(rDoc, 3);
    rDoc.DoMerge(1, 1, 2, 2, 0);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2, 2, 1);

    // The 2:1 image spans 511x255 px centered in B2:C3, covering rows 0..126 of C3's tile.
    const Bitmap aTile
        = paintTwips(*pModelObj, 2 * kTileTwips, 2 * kTileTwips, kTileTwips, kTileTwips);
    CPPUNIT_ASSERT_EQUAL(kImageColor, pixelAt(aTile, 128, 30));
    CPPUNIT_ASSERT_EQUAL(kImageColor, pixelAt(aTile, 254, 30));
    CPPUNIT_ASSERT(kImageColor != pixelAt(aTile, 255, 30));
    CPPUNIT_ASSERT(kImageColor != pixelAt(aTile, 128, 160));
}

// Right-to-left sheets

// On a right-to-left sheet, B2's image should stay inside B2, keep its grid lines free, and
// appear mirrored in the document-order tile.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellRightToLeftStaysInCell)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    const Bitmap aTile = paintRightToLeftHalvesTile(*pModelObj, pViewData->GetDocument());

    // Neighboring cells A2 and C2:D2 should contain neither half of the image.
    const tools::Rectangle aFromC2(Point(130, 66), Point(255, 125));
    const tools::Rectangle aA2(Point(0, 66), Point(61, 125));
    CPPUNIT_ASSERT(hasImageColor(aTile, tools::Rectangle(Point(66, 66), Point(125, 125))));
    CPPUNIT_ASSERT(!hasImageColor(aTile, aFromC2));
    CPPUNIT_ASSERT(!hasImageColor(aTile, aA2));
    CPPUNIT_ASSERT(!hasImageColor(aTile, aFromC2, kImageRightColor));
    CPPUNIT_ASSERT(!hasImageColor(aTile, aA2, kImageRightColor));

    // Document-order mirroring swaps the image halves inside B2, checked 5 px from the center.
    const tools::Rectangle aLeftOfB2(Point(66, 66), Point(90, 125));
    const tools::Rectangle aRightOfB2(Point(101, 66), Point(125, 125));
    CPPUNIT_ASSERT(hasImageColor(aTile, aRightOfB2));
    CPPUNIT_ASSERT(!hasImageColor(aTile, aLeftOfB2));
    CPPUNIT_ASSERT(hasImageColor(aTile, aLeftOfB2, kImageRightColor));
    CPPUNIT_ASSERT(!hasImageColor(aTile, aRightOfB2, kImageRightColor));

    // Column 126 is the right edge of the image. Column 127 and row 127 keep the grid lines.
    CPPUNIT_ASSERT_EQUAL(kImageColor, pixelAt(aTile, 126, 96));

    const Color aRightLine = pixelAt(aTile, 127, 96);
    CPPUNIT_ASSERT(aRightLine != kImageColor);
    CPPUNIT_ASSERT(aRightLine != kImageRightColor);
    CPPUNIT_ASSERT_EQUAL(pixelAt(aTile, 127, 32), aRightLine);
    const Color aBottomLine = pixelAt(aTile, 96, 127);
    CPPUNIT_ASSERT(aBottomLine != kImageColor);
    CPPUNIT_ASSERT(aBottomLine != kImageRightColor);
    CPPUNIT_ASSERT_EQUAL(pixelAt(aTile, 32, 127), aBottomLine);
}

// Thumbnail and PDF pages

// A merged cell image split across a page break should clip to each page's content area.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellPrintClipsAtRowBreak)
{
    createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    // B2:B3 spans two 8000-twip rows with a tall 1:40 image split by a row break at row 3.
    rDoc.SetRowHeightRange(1, 2, 0, 8000);
    rDoc.SetManualHeight(1, 2, 0, true);
    rDoc.DoMerge(1, 1, 1, 2, 0);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2, 1, 40);

    SvMemoryStream aPdf;
    exportTwoPagePdf(rDoc, mxComponent, maTempFile.GetURL(), aPdf);

    std::shared_ptr<vcl::pdf::PDFium> pPdfium = vcl::pdf::PDFiumLibrary::get();
    if (!pPdfium)
        return;

    std::unique_ptr<vcl::pdf::PDFiumDocument> pPdfDocument
        = pPdfium->openDocument(aPdf.GetData(), aPdf.GetSize(), OString());
    CPPUNIT_ASSERT(pPdfDocument);
    CPPUNIT_ASSERT_EQUAL(2, pPdfDocument->getPageCount());

    // Top and bottom 2 cm margins cover more than 1/20 of the page height and must stay clean.
    const Bitmap aPage1 = renderPdfPage(*pPdfium, *pPdfDocument, 0);
    const tools::Long nHeight1 = aPage1.GetSizePixel().Height();
    CPPUNIT_ASSERT(pageRowsHaveImageColor(aPage1, 0, nHeight1 - 1));
    CPPUNIT_ASSERT(!pageRowsHaveImageColor(aPage1, nHeight1 - nHeight1 / 20, nHeight1 - 1));

    const Bitmap aPage2 = renderPdfPage(*pPdfium, *pPdfDocument, 1);
    const tools::Long nHeight2 = aPage2.GetSizePixel().Height();
    CPPUNIT_ASSERT(pageRowsHaveImageColor(aPage2, 0, nHeight2 - 1));
    CPPUNIT_ASSERT(!pageRowsHaveImageColor(aPage2, 0, nHeight2 / 20));
}

// Vector content

// Vector content should emit a formula cell's image in the extras layer, centered and fitted.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellInVectorContent)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    setTileCells(rDoc, 1);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2, 4, 2);

    const std::vector<boost::property_tree::ptree> aGraphics
        = extrasGraphicsOfRow(requestFirstBlock(*pModelObj), aB2.Row());
    CPPUNIT_ASSERT_EQUAL(size_t(1), aGraphics.size());
    CPPUNIT_ASSERT_EQUAL(4, aGraphics[0].get<int>("width"));
    CPPUNIT_ASSERT_EQUAL(2, aGraphics[0].get<int>("height"));

    // An upright graphic matrix holds [right, 0, 0, bottom, left, top] as [cell, offset] pairs.
    const std::vector<boost::property_tree::ptree> aMatrix = arrayOf(aGraphics[0], "matrix");
    CPPUNIT_ASSERT_EQUAL(size_t(6), aMatrix.size());

    // Excluding the 15-twip grid line leaves 2652x2652 twips. The 4:2 image spans y 663..1989.
    assertCellPosition(aMatrix[4], 1, 0.0);
    assertCellPosition(aMatrix[0], 1, 2652.0);
    assertCellPosition(aMatrix[5], 1, 663.0);
    assertCellPosition(aMatrix[3], 1, 1989.0);

    // Fetching the graphic by checksum should return a PNG header line followed by PNG bytes.
    const std::string aAnswer = pModelObj->getVectorResource(
        ".uno:VectorRenderingGraphics?checksum=" + aGraphics[0].get<std::string>("checksum"));
    const size_t nHeaderEnd = aAnswer.find('\n');
    CPPUNIT_ASSERT(nHeaderEnd != std::string::npos);
    std::stringstream aHeaderStream(aAnswer.substr(0, nHeaderEnd));
    boost::property_tree::ptree aHeader;
    boost::property_tree::read_json(aHeaderStream, aHeader);
    CPPUNIT_ASSERT_EQUAL(std::string("image/png"), aHeader.get<std::string>("mime"));
    CPPUNIT_ASSERT_EQUAL(std::string("\x89PNG"), aAnswer.substr(nHeaderEnd + 1, 4));
}

// Vector content letting go of unused images

// A replaced cell image should stay available for one more request and drop on the next.
// Restoring the dropped oldest image should cache it again.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellVectorContentLetsGoOfOldImages)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    // Replace B2's image three times, requesting the first block after each change.
    setTileCells(rDoc, 1);
    const std::vector<std::string> aChecksums
        = checksumsOfChangingB2(*pModelObj, *pViewData->GetDocShell(), 3);

    CPPUNIT_ASSERT(aChecksums[0] != aChecksums[1]);
    CPPUNIT_ASSERT(aChecksums[1] != aChecksums[2]);
    CPPUNIT_ASSERT(aChecksums[0] != aChecksums[2]);

    // The latest image and the previous one stay available, while the oldest is dropped.
    CPPUNIT_ASSERT(isGraphicHeld(*pModelObj, aChecksums[2]));
    CPPUNIT_ASSERT(isGraphicHeld(*pModelObj, aChecksums[1]));
    CPPUNIT_ASSERT(!isGraphicHeld(*pModelObj, aChecksums[0]));

    // Restore the first image in B2, as after an undo.
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2);
    pViewData->GetDocShell()->PostPaint(ScRange(aB2), PaintPartFlags::Grid, SC_PF_TESTMERGE);
    const std::vector<boost::property_tree::ptree> aGraphics
        = extrasGraphicsOfRow(requestFirstBlock(*pModelObj), aB2.Row());
    CPPUNIT_ASSERT_EQUAL(size_t(1), aGraphics.size());
    CPPUNIT_ASSERT_EQUAL(aChecksums[0], aGraphics[0].get<std::string>("checksum"));

    // A follow-up request expires any unused images, confirming the restored one stays held.
    requestFirstBlock(*pModelObj);
    CPPUNIT_ASSERT(isGraphicHeld(*pModelObj, aChecksums[0]));
}

// Deleting a picture should keep its image for the next request and drop it on the one after,
// even when no new image is added.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellVectorContentLetsGoOfDeletedObjectImage)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();
    setTileCells(rDoc, 1);

    const rtl::Reference<SdrGrafObj> xPicture
        = insertPictureOverA1(rDoc, *pViewData->GetDocShell());

    const std::string aPicture = heldPictureChecksum(*pModelObj);

    SdrPage* pPage = xPicture->getSdrPageFromSdrObject();
    CPPUNIT_ASSERT(pPage);
    pPage->RemoveObject(xPicture->GetOrdNum());

    // The first request after deletion still holds the image.
    CPPUNIT_ASSERT(drawingChecksums(requestFirstBlock(*pModelObj)).empty());
    CPPUNIT_ASSERT(isGraphicHeld(*pModelObj, aPicture));

    // The next request drops it.
    requestFirstBlock(*pModelObj);
    CPPUNIT_ASSERT(!isGraphicHeld(*pModelObj, aPicture));
}

// Deleting a sheet should keep its cell images for the next request and drop them after.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellVectorContentLetsGoOfDeletedSheetImage)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScDocShell* pDocShell = dynamic_cast<ScDocShell*>(pModelObj->GetEmbeddedObject());
    CPPUNIT_ASSERT(pDocShell);
    const std::string aImage = heldImageOfSecondSheet(*pModelObj, *pDocShell);

    CPPUNIT_ASSERT(pDocShell->GetDocFunc().DeleteTable(1, false));

    // The first request on sheet 0 still holds the deleted sheet's image, and the next drops it.
    requestFirstBlock(*pModelObj);
    CPPUNIT_ASSERT(isGraphicHeld(*pModelObj, aImage));
    requestFirstBlock(*pModelObj);
    CPPUNIT_ASSERT(!isGraphicHeld(*pModelObj, aImage));
}

// Vector content keeping still-named images

// Updating cell images and pushing deltas should keep the image of an unchanged picture on
// the sheet.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellVectorContentKeepsObjectImage)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();
    setTileCells(rDoc, 1);

    insertPictureOverA1(rDoc, *pViewData->GetDocShell());
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2);

    const std::string aPicture = heldPictureChecksum(*pModelObj);

    // Replace B2's image twice and push each delta while the picture stays unchanged.
    const OString aPartId = rDoc.GetTabGuid(0).getString();
    for (tools::Long nWidth = 2; nWidth <= 3; ++nWidth)
    {
        setImageCell(rDoc, aB2, nWidth, 1);
        pViewData->GetDocShell()->PostPaint(ScRange(aB2), PaintPartFlags::Grid, SC_PF_TESTMERGE);
        tools::JsonWriter aPushWriter;
        pModelObj->pushVectorPrimitivesDelta(aPushWriter, aPartId,
                                             sc::VectorContent::constCellPositionsMode);
        CPPUNIT_ASSERT(aPushWriter.finishAndGetAsOString() != tools::JsonWriter::EMPTY_DOCUMENT);
    }

    CPPUNIT_ASSERT(isGraphicHeld(*pModelObj, aPicture));
}

// A bitmap fill used by a shape preview should stay cached across block requests even though
// no cell or placed shape uses it.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellVectorContentKeepsShapeGhostImage)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    // Request the drag preview for a rectangle shape.
    const auto ghostOfRectangle = [pModelObj]()
    {
        tools::JsonWriter aWriter;
        pModelObj->getCommandValues(
            aWriter, KitParsedCommand::parse(".uno:ShapeGhost?Shape=BasicShapes.rectangle"));
        std::stringstream aStream(aWriter.finishAndGetAsStdString());
        boost::property_tree::ptree aTree;
        boost::property_tree::read_json(aStream, aTree);
        return aTree;
    };

    // Request one preview to initialize the default style, then give it a 4x4 bitmap fill.
    ghostOfRectangle();
    ScDrawLayer* pDrawLayer = rDoc.GetDrawLayer();
    CPPUNIT_ASSERT(pDrawLayer);
    SfxStyleSheet* pStyle = pDrawLayer->GetDefaultStyleSheet();
    CPPUNIT_ASSERT(pStyle);
    Bitmap aBitmap(Size(4, 4), vcl::PixelFormat::N24_BPP);
    aBitmap.Erase(kImageColor);
    pStyle->GetItemSet().Put(XFillStyleItem(css::drawing::FillStyle_BITMAP));
    pStyle->GetItemSet().Put(XFillBitmapItem(OUString(), GraphicObject(Graphic(aBitmap))));

    std::set<std::string> aChecksums;
    collectChecksums(ghostOfRectangle().get_child("commandValues.objects"), aChecksums);
    CPPUNIT_ASSERT_EQUAL(size_t(1), aChecksums.size());
    const std::string aImage = *aChecksums.begin();

    // Request the first block twice to expire any unused content images.
    requestFirstBlock(*pModelObj);
    requestFirstBlock(*pModelObj);
    CPPUNIT_ASSERT(isGraphicHeld(*pModelObj, aImage));
}

// Replacing images on the first sheet should keep an image that only the second sheet displays.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellVectorContentKeepsImageOfOtherSheet)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScDocShell* pDocShell = dynamic_cast<ScDocShell*>(pModelObj->GetEmbeddedObject());
    CPPUNIT_ASSERT(pDocShell);
    ScDocument& rDoc = pDocShell->GetDocument();

    // Calculate B2 on sheet 0 before attaching the second sheet's image to avoid replacing it.
    const ScAddress aB2(1, 1, 0);
    rDoc.SetString(aB2, u"=1"_ustr);
    rDoc.CalcAll();
    const std::string aImage = heldImageOfSecondSheet(*pModelObj, *pDocShell);

    // Replace B2's image twice on sheet 0 and request its first block after each change.
    for (tools::Long nWidth = 2; nWidth <= 3; ++nWidth)
    {
        setImageResult(rDoc, aB2, nWidth, 1);
        pDocShell->PostPaint(ScRange(aB2), PaintPartFlags::Grid, SC_PF_TESTMERGE);
        requestFirstBlock(*pModelObj);
    }
    CPPUNIT_ASSERT(isGraphicHeld(*pModelObj, aImage));
}

// Error cases: stale merged origin

// A tile should recalculate a dirty merged origin outside the tile before drawing its image.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellStaleOriginInTile)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    setTileCells(rDoc, 3);
    rDoc.DoMerge(1, 1, 2, 2, 0);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2);
    CPPUNIT_ASSERT(hasImageColor(
        paintTwips(*pModelObj, 2 * kTileTwips, 2 * kTileTwips, kTileTwips, kTileTwips),
        kWholeTile));

    // Dirty B2 outside C3's tile. Recalculating =1 replaces the image with a number.
    rDoc.GetFormulaCell(aB2)->SetDirty();

    CPPUNIT_ASSERT(!hasImageColor(
        paintTwips(*pModelObj, 2 * kTileTwips, 2 * kTileTwips, kTileTwips, kTileTwips),
        kWholeTile));
    CPPUNIT_ASSERT(!isImageCell(rDoc, aB2));
}

// Error cases: hidden column

// A cell image in a hidden column should not be drawn while keeping the cell's image result.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellHiddenColumn)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    setTileCells(rDoc, 1);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2);
    CPPUNIT_ASSERT(
        hasImageColor(paintTwips(*pModelObj, 0, 0, 2 * kTileTwips, 2 * kTileTwips), kWholeTile));

    // Hide column B after verifying the image initially appears.
    rDoc.SetColHidden(1, 1, 0, true);
    CPPUNIT_ASSERT(
        !hasImageColor(paintTwips(*pModelObj, 0, 0, 2 * kTileTwips, 2 * kTileTwips), kWholeTile));
    CPPUNIT_ASSERT(isImageCell(rDoc, aB2));
}

// Error cases: protection and conditional style

// A "Hide all" cell on a protected sheet should not draw its image.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellProtectedHideAll)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    setTileCells(rDoc, 1);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2);
    CPPUNIT_ASSERT(
        hasImageColor(paintTwips(*pModelObj, 0, 0, 2 * kTileTwips, 2 * kTileTwips), kWholeTile));

    // Mark B2 "Hide all" and protect the sheet.
    rDoc.ApplyAttr(aB2.Col(), aB2.Row(), aB2.Tab(),
                   ScProtectionAttr(/*bProtect*/ false, /*bHFormula*/ false, /*bHCell*/ true));
    ScTableProtection aProtection;
    aProtection.setProtected(true);
    rDoc.SetTabProtection(aB2.Tab(), &aProtection);
    CPPUNIT_ASSERT(
        !hasImageColor(paintTwips(*pModelObj, 0, 0, 2 * kTileTwips, 2 * kTileTwips), kWholeTile));
    CPPUNIT_ASSERT(isImageCell(rDoc, aB2));
}

// Error cases: hide when printing

// A "Hide when printing" merged range split across a page break should draw on neither page.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellHidePrintMergedAcrossPageBreak)
{
    createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    rDoc.SetRowHeightRange(1, 2, 0, 8000);
    rDoc.SetManualHeight(1, 2, 0, true);
    rDoc.DoMerge(1, 1, 1, 2, 0);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2, 1, 40);
    rDoc.ApplyAttr(aB2.Col(), aB2.Row(), aB2.Tab(),
                   ScProtectionAttr(/*bProtect*/ false, /*bHFormula*/ false, /*bHCell*/ false,
                                    /*bHPrint*/ true));

    SvMemoryStream aPdf;
    exportTwoPagePdf(rDoc, mxComponent, maTempFile.GetURL(), aPdf);

    std::shared_ptr<vcl::pdf::PDFium> pPdfium = vcl::pdf::PDFiumLibrary::get();
    if (!pPdfium)
        return;

    std::unique_ptr<vcl::pdf::PDFiumDocument> pPdfDocument
        = pPdfium->openDocument(aPdf.GetData(), aPdf.GetSize(), OString());
    CPPUNIT_ASSERT(pPdfDocument);
    CPPUNIT_ASSERT_EQUAL(2, pPdfDocument->getPageCount());

    // Neither page 1 with origin B2 nor page 2 with only B3 should draw the image.
    const Bitmap aPage1 = renderPdfPage(*pPdfium, *pPdfDocument, 0);
    CPPUNIT_ASSERT(!pageRowsHaveImageColor(aPage1, 0, aPage1.GetSizePixel().Height() - 1));
    const Bitmap aPage2 = renderPdfPage(*pPdfium, *pPdfDocument, 1);
    CPPUNIT_ASSERT(!pageRowsHaveImageColor(aPage2, 0, aPage2.GetSizePixel().Height() - 1));
    CPPUNIT_ASSERT(isImageCell(rDoc, aB2));
}

// Error cases: show formula and edited cell

// Show Formula should display the formula text instead of the image while keeping the result.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellShowFormula)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScDocument& rDoc = pViewData->GetDocument();

    setTileCells(rDoc, 1);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2);
    CPPUNIT_ASSERT_EQUAL(kImageColor, pixelAt(paintTileOfB2(*pModelObj), 128, 128));

    // Toggle Show Formula after verifying the image initially appears.
    dispatchCommand(mxComponent, u".uno:ToggleFormula"_ustr, {});
    const Bitmap aTile = paintTileOfB2(*pModelObj);
    const tools::Rectangle aCell(Point(4, 4), Point(251, 251));
    CPPUNIT_ASSERT(!hasImageColor(aTile, aCell));
    CPPUNIT_ASSERT(hasInk(aTile, aCell));
    CPPUNIT_ASSERT(isImageCell(rDoc, aB2));
}

// An image cell being edited in place should show its editor instead of its image.
CPPUNIT_TEST_FIXTURE(ScTiledRenderingTest, testImageCellEditedCellShowsEditor)
{
    ScModelObj* pModelObj = createDoc("empty.ods");
    ScViewData* pViewData = ScDocShell::GetViewData();
    CPPUNIT_ASSERT(pViewData);
    ScTabViewShell* pViewShell = pViewData->GetViewShell();
    CPPUNIT_ASSERT(pViewShell);
    ScDocument& rDoc = pViewData->GetDocument();

    setTileCells(rDoc, 1);
    const ScAddress aB2(1, 1, 0);
    setImageCell(rDoc, aB2);
    const tools::Rectangle aCell(Point(4, 4), Point(251, 251));
    CPPUNIT_ASSERT(hasImageColor(paintTileOfB2(*pModelObj), aCell));

    // Enter edit mode on B2 without committing.
    typeCharsInCell("x", 1, 1, pViewShell, pModelObj, false, /*bCommit*/ false);
    CPPUNIT_ASSERT(hasEditView(*pViewData));

    CPPUNIT_ASSERT(!hasImageColor(paintTileOfB2(*pModelObj), aCell));
    CPPUNIT_ASSERT(isImageCell(rDoc, aB2));
}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
