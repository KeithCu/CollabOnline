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

#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <basegfx/matrix/b2dhommatrix.hxx>
#include <drawinglayer/geometry/viewinformation2d.hxx>
#include <drawinglayer/primitive2d/Primitive2DContainer.hxx>
#include <drawinglayer/primitive2d/objectinfoprimitive2d.hxx>
#include <drawinglayer/primitive2d/transformprimitive2d.hxx>
#include <drawinglayer/processor2d/objectinfoextractor2d.hxx>
#include <rtl/ustring.hxx>

using namespace drawinglayer;

namespace
{
class ObjectInfoExtractor2DTest : public CppUnit::TestFixture
{
};

CPPUNIT_TEST_FIXTURE(ObjectInfoExtractor2DTest, testFindsObjectInfoBelowTransform)
{
    // The title and description of an SVG are an ObjectInfoPrimitive2D below the transformation
    // that maps its viewBox, which is not a group, and the extractor finds it there.
    primitive2d::Primitive2DContainer aContent{ new primitive2d::ObjectInfoPrimitive2D(
        primitive2d::Primitive2DContainer(), u"name"_ustr, u"title"_ustr, u"desc"_ustr) };
    const primitive2d::Primitive2DContainer aSequence{ new primitive2d::TransformPrimitive2D(
        basegfx::B2DHomMatrix(), std::move(aContent)) };

    processor2d::ObjectInfoPrimitiveExtractor2D aExtractor{ geometry::ViewInformation2D() };
    aExtractor.process(aSequence);
    const primitive2d::ObjectInfoPrimitive2D* pFound = aExtractor.getResult();
    CPPUNIT_ASSERT(pFound);
    CPPUNIT_ASSERT_EQUAL(u"name"_ustr, pFound->getName());
    CPPUNIT_ASSERT_EQUAL(u"title"_ustr, pFound->getTitle());
    CPPUNIT_ASSERT_EQUAL(u"desc"_ustr, pFound->getDesc());
}
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
