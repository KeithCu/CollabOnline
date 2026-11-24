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

#include <test/bootstrapfixture.hxx>
#include <test/cppunitasserthelper.hxx>

#include <com/sun/star/beans/PropertyAttribute.hpp>
#include <com/sun/star/beans/XPropertyContainer.hpp>
#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/beans/XPropertySetInfo.hpp>
#include <com/sun/star/document/DocumentProperties.hpp>
#include <com/sun/star/document/XDocumentProperties.hpp>
#include <com/sun/star/document/XDocumentPropertiesSupplier.hpp>
#include <com/sun/star/graphic/XGraphic.hpp>
#include <com/sun/star/lang/IllegalArgumentException.hpp>
#include <com/sun/star/lang/XMultiServiceFactory.hpp>
#include <com/sun/star/sheet/ResultEvent.hpp>
#include <com/sun/star/sheet/XAddIn.hpp>
#include <com/sun/star/sheet/XResultListener.hpp>
#include <com/sun/star/sheet/XVolatileResult.hpp>
#include <com/sun/star/table/CellAddress.hpp>
#include <org/collaboraoffice/sheet/XVolatileResultHardRecalc.hpp>
#include <org/collaboraoffice/sheet/addin/XPythonComputeFunctions.hpp>
#include <org/collaboraoffice/sheet/AddInFunctionCapability.hpp>
#include <org/collaboraoffice/sheet/VolatileResultDetail.hpp>
#include <org/collaboraoffice/sheet/XAddInFunctionCapabilities.hpp>
#include <org/collaboraoffice/sheet/XVolatileResultClaim.hpp>
#include <org/collaboraoffice/sheet/XVolatileResultDetail.hpp>
#include <cpo/uno/Reference.hxx>
#include <cpo/uno/TypeClass.hpp>
#include <cpo/uno/XInterface.hpp>

#include <osl/process.h>
#include <comphelper/base64.hxx>
#include <comphelper/processfactory.hxx>
#include <cppuhelper/implbase.hxx>
#include <formula/errorcodes.hxx>
#include <o3tl/cppunittraitshelper.hxx>
#include <o3tl/safeint.hxx>
#include <rtl/crc.h>
#include <rtl/ref.hxx>
#include <rtl/strbuf.hxx>
#include <tools/json_writer.hxx>
#include <tools/stream.hxx>
#include <tools/zcodec.hxx>
#include <vcl/BitmapPalette.hxx>
#include <vcl/TypeSerializer.hxx>
#include <vcl/animate/Animation.hxx>
#include <vcl/animate/AnimationFrame.hxx>
#include <vcl/bitmap.hxx>
#include <vcl/filter/PngImageWriter.hxx>
#include <vcl/gdimtf.hxx>
#include <vcl/graph.hxx>
#include <vcl/graphicfilter.hxx>
#include <vcl/metaact.hxx>
#include <vcl/scheduler.hxx>
#include <vcl/svapp.hxx>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <initializer_list>
#include <iterator>
#include <sstream>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <anyjson.hxx>
#include <bridge.hxx>
#include <bridge.h>

using namespace css;
using namespace cpo;

namespace
{
class CapturingResultListener final : public cppu::WeakImplHelper<sheet::XResultListener>
{
public:
    void modified(const sheet::ResultEvent& aEvent) override { m_aValues.push_back(aEvent.Value); }

    void disposing(const lang::EventObject&) override {}

    sal_Int32 count() const
    {
        return static_cast<sal_Int32>(m_aValues.size());
    }

    cpo::uno::Any at(sal_Int32 nIndex) const
    {
        CPPUNIT_ASSERT(nIndex >= 0);
        CPPUNIT_ASSERT(o3tl::make_unsigned(nIndex) < m_aValues.size());
        return m_aValues[o3tl::make_unsigned(nIndex)];
    }

    cpo::uno::Any last() const
    {
        CPPUNIT_ASSERT(!m_aValues.empty());
        return m_aValues.back();
    }

private:
    std::vector<cpo::uno::Any> m_aValues;
};

// Test whether aValue is FormulaError::Busy.
bool isBusy(const cpo::uno::Any& aValue)
{
    double f = 0;
    return (aValue >>= f) && GetDoubleErrorValue(f) == FormulaError::Busy;
}

// Test whether xVol is currently pending by probing its immediate listener callback.
bool isPendingNow(const uno::Reference<sheet::XVolatileResult>& xVol)
{
    rtl::Reference<CapturingResultListener> xProbe(new CapturingResultListener);
    xVol->addResultListener(xProbe);
    xVol->removeResultListener(xProbe);
    return isBusy(xProbe->last());
}

// Queued request captured by the test callback. Empty id means none.
struct TakenRequest
{
    OUString id;
    std::string code;
    std::string data;
    bool hasData = false;
    bool shared = false;
    std::optional<std::string> initScript; // UTF-8; nothing if the document has none
};

std::vector<TakenRequest> g_aTaken;
int g_nRefuseAfter = -1; // -1: accept all
int g_nWakeups = 0;

int testRequestCb(void* /*userdata*/, const pythoncompute_request* pRequest)
{
    // The kit's callback writes a socket: never under Solar. (An assert would be swallowed
    // by take_requests; refusing makes the caller's delivery count fail instead.)
    if (Application::GetSolarMutex().IsCurrentThread())
        return 0;
    if (g_nRefuseAfter >= 0 && static_cast<int>(g_aTaken.size()) >= g_nRefuseAfter)
        return 0;
    TakenRequest& rTaken = g_aTaken.emplace_back();
    rTaken.id = OUString(pRequest->id, pRequest->idLen, RTL_TEXTENCODING_UTF8);
    rTaken.code.assign(pRequest->code, pRequest->codeLen);
    rTaken.hasData = pRequest->data != nullptr;
    if (rTaken.hasData)
        rTaken.data.assign(pRequest->data, pRequest->dataLen);
    rTaken.shared = pRequest->shared != 0;
    if (pRequest->initScript)
        rTaken.initScript.emplace(pRequest->initScript, pRequest->initScriptLen);
    return 1;
}

void testWakeup() { ++g_nWakeups; }

using co::pythoncompute::ReplyResult;
using co::pythoncompute::ResultKind;

// Drain the outbox as the kit does and return the last request, if any.
TakenRequest takeLastEmit()
{
    g_aTaken.clear();
    SolarMutexReleaser aReleaser; // as in the kit
    pythoncompute_take_requests(testRequestCb, nullptr);
    return g_aTaken.empty() ? TakenRequest() : g_aTaken.back();
}

int completeStr(const std::string& s)
{
    return pythoncompute_complete(s.data(), static_cast<int32_t>(s.size()));
}

// Build a raw JSON reply for sId with rest after the id, for malformed or deep replies.
std::string reply(std::u16string_view sId, std::string_view rest)
{
    return "{\"id\":\"" + std::string(OUStringToOString(sId, RTL_TEXTENCODING_UTF8)) + "\","
           + std::string(rest) + "}";
}

// Return whether rTaken asks for the shared session, asserting that a request was taken.
bool requestShared(const TakenRequest& rTaken)
{
    CPPUNIT_ASSERT_MESSAGE("expected a queued request", !rTaken.id.isEmpty());
    return rTaken.shared;
}

// Minimal document model supplying user-defined properties as the hidden caller argument.
class FakeDocument final
    : public cppu::WeakImplHelper<beans::XPropertySet, document::XDocumentPropertiesSupplier>
{
public:
    FakeDocument()
        : m_xProps(document::DocumentProperties::create(comphelper::getProcessComponentContext()))
    {
    }

    void setUserProperty(const OUString& rName, const cpo::uno::Any& rValue)
    {
        m_xProps->getUserDefinedProperties()->addProperty(
            rName, beans::PropertyAttribute::REMOVABLE, rValue);
    }

    // XDocumentPropertiesSupplier
    uno::Reference<document::XDocumentProperties> getDocumentProperties() override
    {
        return m_xProps;
    }

    // XPropertySet: the AddIn does not use it.
    uno::Reference<beans::XPropertySetInfo> getPropertySetInfo() override { return {}; }
    void setPropertyValue(const OUString&, const cpo::uno::Any&) override {}
    cpo::uno::Any getPropertyValue(const OUString&) override { return {}; }
    void addPropertyChangeListener(const OUString&,
                                   const uno::Reference<beans::XPropertyChangeListener>&) override
    {
    }
    void
    removePropertyChangeListener(const OUString&,
                                 const uno::Reference<beans::XPropertyChangeListener>&) override
    {
    }
    void addVetoableChangeListener(const OUString&,
                                   const uno::Reference<beans::XVetoableChangeListener>&) override
    {
    }
    void
    removeVetoableChangeListener(const OUString&,
                                 const uno::Reference<beans::XVetoableChangeListener>&) override
    {
    }

private:
    uno::Reference<document::XDocumentProperties> m_xProps;
};

// Serialize a single Calc argument as request data JSON.
OUString dataJson(const cpo::uno::Any& aValue)
{
    return OUString::fromUtf8(co::pythoncompute::buildDataJson({ aValue }));
}

// Build an ok reply for sId with numeric result fResult.
std::string okReply(const OUString& sId, double fResult)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", sId);
    aWriter.put("status", "ok");
    aWriter.put("result", fResult);
    return aWriter.finishAndGetAsStdString();
}

// Build an ok reply for sId with text result sResult.
std::string okReply(const OUString& sId, const OUString& sResult)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", sId);
    aWriter.put("status", "ok");
    aWriter.put("result", sResult);
    return aWriter.finishAndGetAsStdString();
}

// Build an error reply for sId with error text sError, an optional transient flag, and the
// traceback sTraceback unless it is empty.
std::string errorReply(std::string_view sId, std::string_view sError, bool bTransient = false,
                       std::string_view sTraceback = {})
{
    tools::JsonWriter aWriter;
    aWriter.put("id", sId);
    aWriter.put("status", "error");
    aWriter.put("error", sError);
    if (!sTraceback.empty())
        aWriter.put("traceback", sTraceback);
    if (bTransient)
        aWriter.put("transient", true);
    return aWriter.finishAndGetAsStdString();
}

// Complete request sId with numeric result fResult.
int completeOk(const OUString& sId, double fResult) { return completeStr(okReply(sId, fResult)); }

// Complete request sId with text result sResult.
int completeOk(const OUString& sId, const OUString& sResult)
{
    return completeStr(okReply(sId, sResult));
}

// Complete request sId with a transient error reply.
int completeTransient(const OUString& sId, const OUString& sError)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", sId);
    aWriter.put("status", "error");
    aWriter.put("error", sError);
    aWriter.put("transient", true);
    return completeStr(aWriter.finishAndGetAsStdString());
}

// Complete request sId with numeric fResult and "session_reset": true.
int completeOkSessionReset(const OUString& sId, double fResult)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", sId);
    aWriter.put("status", "ok");
    aWriter.put("result", fResult);
    aWriter.put("session_reset", true);
    return completeStr(aWriter.finishAndGetAsStdString());
}

// Build an ok reply for request "1", letting fillResult populate its result array.
template <typename F> std::string okReplyWith(F fillResult)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", "1");
    aWriter.put("status", "ok");
    {
        auto aResult = aWriter.startArray("result");
        fillResult(aWriter);
    }
    return aWriter.finishAndGetAsStdString();
}

// Build a reply to request sId whose other fields fillRest writes.
template <typename F> std::string replyWith(const OUString& sId, F fillRest)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", sId);
    fillRest(aWriter);
    return aWriter.finishAndGetAsStdString();
}

// Get the reason, details and output xVol reports through XVolatileResultDetail.
org::collaboraoffice::sheet::VolatileResultDetail
detailOf(const uno::Reference<sheet::XVolatileResult>& xVol)
{
    const uno::Reference<org::collaboraoffice::sheet::XVolatileResultDetail> xDetail(
        xVol, uno::UNO_QUERY_THROW);
    return xDetail->getDetail();
}

// Convert request id sId to the UTF-8 form the string_view reply helpers take.
OString utf8(std::u16string_view sId) { return OUStringToOString(sId, RTL_TEXTENCODING_UTF8); }

// Get the numeric value at (nRow, nCol) of rGrid.
double gridNumber(const cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>>& rGrid,
                  sal_Int32 nRow, sal_Int32 nCol)
{
    CPPUNIT_ASSERT(nRow >= 0);
    CPPUNIT_ASSERT(nRow < rGrid.getLength());
    CPPUNIT_ASSERT(nCol >= 0);
    CPPUNIT_ASSERT(nCol < rGrid[nRow].getLength());
    double f = 0.0;
    CPPUNIT_ASSERT(rGrid[nRow][nCol] >>= f);
    return f;
}

table::CellAddress cellA1() { return table::CellAddress(0, 0, 0); }

// 10x1 and 1x2 PNG images with distinct dimensions.
constexpr char kPngWideB64[]
    = "iVBORw0KGgoAAAANSUhEUgAAAAoAAAABCAIAAABol6gpAAAA"
      "DUlEQVR42mNgaGDAgwBNnwUB+nIJ0wAAAABJRU5ErkJggg==";
constexpr char kPngTallB64[]
    = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAACCAIAAAAW4yFwAAAAEE"
      "lEQVR4nGNgaGBgYGhgAAAECAEBg8CJQQAAAABJRU5ErkJggg==";

/** The id of the one request the AddIn queued since the last take; fails if none. */
OUString takeEmittedId()
{
    const OUString sId = takeLastEmit().id;
    CPPUNIT_ASSERT_MESSAGE("expected a queued request", !sId.isEmpty());
    return sId;
}

class Test : public test::BootstrapFixture
{
public:
    virtual void setUp() override;
    virtual void tearDown() override;

protected:
    cpo::uno::Reference<org::collaboraoffice::sheet::addin::XPythonComputeFunctions> mxPy;
    cpo::uno::Reference<css::sheet::XAddIn> mxAddIn;
    // Document with PythonSharedSession = true for shared-session tests.
    rtl::Reference<FakeDocument> mxShared;
};

/// The Online kit sets COOL_PYTHON_COMPUTE when it brokers =PY() and
/// security.python_compute.enable is on (kit/Kit.cpp).
void setKitBrokers(bool bOn)
{
    OUString aName(u"COOL_PYTHON_COMPUTE"_ustr);
    if (bOn)
    {
        OUString aValue(u"1"_ustr);
        osl_setEnvironment(aName.pData, aValue.pData);
    }
    else
        osl_clearEnvironment(aName.pData);
}

// Set COOL_PYTHON_COMPUTE_SESSION to pSession, or clear it when null.
void setKitSession(const char* pSession)
{
    OUString aName(u"COOL_PYTHON_COMPUTE_SESSION"_ustr);
    if (pSession)
    {
        OUString aValue(OUString::createFromAscii(pSession));
        osl_setEnvironment(aName.pData, aValue.pData);
    }
    else
        osl_clearEnvironment(aName.pData);
}

void Test::setUp()
{
    test::BootstrapFixture::setUp();
    setKitBrokers(true);
    pythoncompute_reset_for_tests();
    g_nRefuseAfter = -1;
    g_nWakeups = 0;
    takeLastEmit();
    auto xFactory(comphelper::getProcessServiceFactory());
    auto xInst
        = xFactory->createInstance(u"org.collaboraoffice.sheet.addin.PythonComputeFunctions"_ustr);
    mxPy.set(xInst, cpo::uno::UNO_QUERY_THROW);
    mxAddIn.set(xInst, cpo::uno::UNO_QUERY_THROW);
    mxShared = new FakeDocument;
    mxShared->setUserProperty(u"PythonSharedSession"_ustr, cpo::uno::Any(true));
}

void Test::tearDown()
{
    pythoncompute_reset_for_tests();
    takeLastEmit();
    mxShared.clear();
    mxAddIn.clear();
    mxPy.clear();
    setKitBrokers(false);
    setKitSession(nullptr);
    test::BootstrapFixture::tearDown();
}

CPPUNIT_TEST_FIXTURE(Test, test_emptyCodeThrows)
{
    try
    {
        mxPy->getPy(cellA1(), {}, u""_ustr, {});
        CPPUNIT_FAIL("expected IllegalArgumentException");
    }
    catch (const lang::IllegalArgumentException& rEx)
    {
        // Parameters 0 and 1 are the hidden caller cell and caller. Code is parameter 2.
        CPPUNIT_ASSERT_EQUAL(sal_Int16(2), rEx.ArgumentPosition);
    }
    CPPUNIT_ASSERT_THROW(mxPy->getPython(cellA1(), {}, u""_ustr, {}),
                         lang::IllegalArgumentException);
}

CPPUNIT_TEST_FIXTURE(Test, test_displayNames)
{
    CPPUNIT_ASSERT_EQUAL(u"getPy"_ustr, mxAddIn->getProgrammaticFuntionName(u"PY"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"getPython"_ustr, mxAddIn->getProgrammaticFuntionName(u"PYTHON"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"PY"_ustr, mxAddIn->getDisplayFunctionName(u"getPy"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"PYTHON"_ustr, mxAddIn->getDisplayFunctionName(u"getPython"_ustr));
    // Parameters 0 and 1 are the hidden caller cell and caller. Code is 2 and data is 3.
    // Calc asks by position in the IDL.
    CPPUNIT_ASSERT(mxAddIn->getDisplayArgumentName(u"getPy"_ustr, 0).isEmpty());
    CPPUNIT_ASSERT(mxAddIn->getDisplayArgumentName(u"getPy"_ustr, 1).isEmpty());
    CPPUNIT_ASSERT_EQUAL(u"code"_ustr, mxAddIn->getDisplayArgumentName(u"getPy"_ustr, 2));
    CPPUNIT_ASSERT_EQUAL(u"data"_ustr, mxAddIn->getDisplayArgumentName(u"getPy"_ustr, 3));
    CPPUNIT_ASSERT_EQUAL(u"data"_ustr, mxAddIn->getDisplayArgumentName(u"getPython"_ustr, 3));
    CPPUNIT_ASSERT(mxAddIn->getArgumentDescription(u"getPy"_ustr, 0).isEmpty());
    CPPUNIT_ASSERT(mxAddIn->getArgumentDescription(u"getPy"_ustr, 1).isEmpty());
    CPPUNIT_ASSERT(!mxAddIn->getArgumentDescription(u"getPy"_ustr, 2).isEmpty());
    CPPUNIT_ASSERT(!mxAddIn->getArgumentDescription(u"getPy"_ustr, 3).isEmpty());
}

CPPUNIT_TEST_FIXTURE(Test, test_functionCapabilities)
{
    // Both functions take the error cells of a range or matrix argument as their error text.
    // Calc reads this once per function when it registers the add-in.
    const cpo::uno::Reference<org::collaboraoffice::sheet::XAddInFunctionCapabilities>
        xCapabilities(mxAddIn, cpo::uno::UNO_QUERY_THROW);
    CPPUNIT_ASSERT_EQUAL(org::collaboraoffice::sheet::AddInFunctionCapability::ERRORS_AS_TEXT,
                         xCapabilities->getFunctionCapabilities(u"getPy"_ustr));
    CPPUNIT_ASSERT_EQUAL(org::collaboraoffice::sheet::AddInFunctionCapability::ERRORS_AS_TEXT,
                         xCapabilities->getFunctionCapabilities(u"getPython"_ustr));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(0), xCapabilities->getFunctionCapabilities(u"getOther"_ustr));
}

CPPUNIT_TEST_FIXTURE(Test, test_getPyReturnsVolatile)
{
    cpo::uno::Any aRet = mxPy->getPy(cellA1(), {}, u"result=1"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(aRet >>= xVol);
    CPPUNIT_ASSERT(xVol.is());

    cpo::uno::Any aRet2 = mxPy->getPython(cellA1(), {}, u"result=1"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol2;
    CPPUNIT_ASSERT(aRet2 >>= xVol2);
    CPPUNIT_ASSERT(xVol2.is());
}

CPPUNIT_TEST_FIXTURE(Test, test_noKitRequestStaysQueued)
{
    // T7: before the kit installs a wakeup (on-load recalc) the request is queued, not
    // failed; the first drain after load sends it.
    cpo::uno::Any aRet = mxPy->getPy(cellA1(), {}, u"result=1"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(aRet >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    double fBusy = 0;
    CPPUNIT_ASSERT(xLis->last() >>= fBusy);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, GetDoubleErrorValue(fBusy));
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());

    pythoncompute_set_wakeup(testWakeup); // installing wakes for the queued request
    CPPUNIT_ASSERT_EQUAL(1, g_nWakeups);
    const TakenRequest emitted = takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(u"result=1"_ustr, OUString::fromUtf8(emitted.code));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
}

CPPUNIT_TEST_FIXTURE(Test, test_withoutKitIsDisabled)
{
    // Without a brokering kit, or when the kit's security.python_compute.enable is off,
    // nothing takes requests: the cell is the Blocked error at once, nothing queued.
    setKitBrokers(false);
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=desktop"_ustr, {}) >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    double fBlocked = 0;
    CPPUNIT_ASSERT(xLis->last() >>= fBlocked);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Blocked, GetDoubleErrorValue(fBlocked));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
}

CPPUNIT_TEST_FIXTURE(Test, test_everyQueuedRequestWakes)
{
    // Each new request wakes the kit, also when an earlier drain took nothing (a load was
    // ongoing): no flag may swallow later wakeups. A cache hit queues nothing and does not.
    pythoncompute_set_wakeup(testWakeup);
    mxPy->getPy(cellA1(), {}, u"result=w1"_ustr, {});
    CPPUNIT_ASSERT_EQUAL(1, g_nWakeups);
    mxPy->getPy(cellA1(), {}, u"result=w2"_ustr, {}); // the kit has not drained
    CPPUNIT_ASSERT_EQUAL(2, g_nWakeups);
    mxPy->getPy(cellA1(), {}, u"result=w2"_ustr, {});
    CPPUNIT_ASSERT_EQUAL(2, g_nWakeups);
    takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(size_t(2), g_aTaken.size());
}

CPPUNIT_TEST_FIXTURE(Test, test_undeliveredRequestsRequeuedInOrder)
{
    mxPy->getPy(cellA1(), {}, u"result=q1"_ustr, {});
    mxPy->getPy(cellA1(), {}, u"result=q2"_ustr, {});
    mxPy->getPy(cellA1(), {}, u"result=q3"_ustr, {});
    g_nRefuseAfter = 1;
    g_aTaken.clear();
    {
        SolarMutexReleaser aReleaser;
        CPPUNIT_ASSERT_EQUAL(1, pythoncompute_take_requests(testRequestCb, nullptr));
    }
    CPPUNIT_ASSERT_EQUAL(2, pythoncompute_queued_count_for_tests());
    g_nRefuseAfter = -1;
    g_aTaken.clear();
    {
        SolarMutexReleaser aReleaser;
        CPPUNIT_ASSERT_EQUAL(2, pythoncompute_take_requests(testRequestCb, nullptr));
    }
    CPPUNIT_ASSERT_EQUAL(u"result=q2"_ustr, OUString::fromUtf8(g_aTaken[0].code));
    CPPUNIT_ASSERT_EQUAL(u"result=q3"_ustr, OUString::fromUtf8(g_aTaken[1].code));
}

CPPUNIT_TEST_FIXTURE(Test, test_recalcsOfOneCellLeaveOneEntry)
{
    // N recalcs with the same args reuse one volatile and one queued request.
    uno::Reference<sheet::XVolatileResult> xFirst;
    for (int i = 0; i < 100; ++i)
    {
        uno::Reference<sheet::XVolatileResult> xVol;
        CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=same"_ustr, {}) >>= xVol);
        if (i == 0)
            xFirst = xVol;
        CPPUNIT_ASSERT_EQUAL(xFirst.get(), xVol.get());
    }
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
}

CPPUNIT_TEST_FIXTURE(Test, test_reentrantGetPyFromRequestCallback)
{
    // T17: the request callback runs outside the AddIn's state; re-entering getPy()
    // from it (as a kit poll callback could) must not deadlock or lose the request.
    mxPy->getPy(cellA1(), {}, u"result=outer"_ustr, {});
    auto cb = [](void* pPy, const pythoncompute_request*) -> int {
        SolarMutexGuard aGuard; // like any Calc caller
        static_cast<org::collaboraoffice::sheet::addin::XPythonComputeFunctions*>(pPy)->getPy(
            cellA1(), {}, u"result=inner"_ustr, {});
        return 1;
    };
    {
        SolarMutexReleaser aReleaser;
        CPPUNIT_ASSERT_EQUAL(1, pythoncompute_take_requests(cb, mxPy.get()));
    }
    CPPUNIT_ASSERT_EQUAL(u"result=inner"_ustr, OUString::fromUtf8(takeLastEmit().code));
}

CPPUNIT_TEST_FIXTURE(Test, test_emitterCompleteRoundTrip)
{

    cpo::uno::Any aRet = mxPy->getPy(cellA1(), {}, u"result=1+1"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(aRet >>= xVol);

    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xLis->count());
    double fBusy = 0;
    CPPUNIT_ASSERT(xLis->at(0) >>= fBusy);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, GetDoubleErrorValue(fBusy));

    const TakenRequest emitted = takeLastEmit();
    CPPUNIT_ASSERT(!emitted.id.isEmpty());
    CPPUNIT_ASSERT(!emitted.hasData);
    CPPUNIT_ASSERT_EQUAL(u"result=1+1"_ustr, OUString::fromUtf8(emitted.code));
    const OUString sId = emitted.id;
    CPPUNIT_ASSERT(!sId.isEmpty());

    // A reply to another id should finish nothing.
    CPPUNIT_ASSERT_EQUAL(0, completeOk(u"not-this-id"_ustr, 2));

    // The matching reply should finish the request with its result.
    CPPUNIT_ASSERT_EQUAL(1, completeOk(sId, 2));

    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis->count());
    double f = 0.0;
    CPPUNIT_ASSERT(xLis->last() >>= f);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, f, 1e-12);

    // A second reply to the same id should find nothing pending.
    CPPUNIT_ASSERT_EQUAL(0, completeOk(sId, 2));
}

CPPUNIT_TEST_FIXTURE(Test, test_emitterCompleteServiceError)
{

    cpo::uno::Any aRet = mxPy->getPy(cellA1(), {}, u"result=err"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(aRet >>= xVol);

    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xLis->count());
    double fBusy = 0;
    CPPUNIT_ASSERT(xLis->at(0) >>= fBusy);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, GetDoubleErrorValue(fBusy));

    const TakenRequest emitted = takeLastEmit();
    const OUString sId = emitted.id;
    CPPUNIT_ASSERT(!sId.isEmpty());
    CPPUNIT_ASSERT_EQUAL(
        1, completeStr(errorReply(OUStringToOString(sId, RTL_TEXTENCODING_UTF8), "boom")));

    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis->count());
    double fErr = 0.0;
    CPPUNIT_ASSERT(xLis->last() >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));

    // An error from the user's code is deterministic: same args, same object, no resend.
    uno::Reference<sheet::XVolatileResult> xAgain;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=err"_ustr, {}) >>= xAgain);
    CPPUNIT_ASSERT_EQUAL(xVol.get(), xAgain.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());
}

CPPUNIT_TEST_FIXTURE(Test, test_lateResultOfOldRequestKeepsNewEntry)
{
    // T3: same key; the old request failed transiently and a new one is pending. A second
    // (duplicate) result for the old id must not touch the new entry; the new result lands.
    pythoncompute_set_retry_ms_for_tests(0);
    uno::Reference<sheet::XVolatileResult> xVol1;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=t3"_ustr, {}) >>= xVol1);
    const OUString sId1 = takeEmittedId();
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(sId1, u"x"_ustr));

    uno::Reference<sheet::XVolatileResult> xVol2;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=t3"_ustr, {}) >>= xVol2);
    const OUString sId2 = takeEmittedId();
    CPPUNIT_ASSERT(sId1 != sId2);

    CPPUNIT_ASSERT_EQUAL(0, completeOk(sId1, 1));
    uno::Reference<sheet::XVolatileResult> xAgain;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=t3"_ustr, {}) >>= xAgain);
    CPPUNIT_ASSERT_EQUAL(xVol2.get(), xAgain.get()); // the late result left the new entry
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol2->addResultListener(xLis);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(sId2, 2));
    double fVal = 0;
    CPPUNIT_ASSERT(xLis->last() >>= fVal);
    CPPUNIT_ASSERT_EQUAL(2.0, fVal);
}
CPPUNIT_TEST_FIXTURE(Test, test_transientErrorRetriesAfterWindow)
{
    // A transient error -> Error with retryAfter: no resend inside the window (no storm),
    // a resend after it.
    // Calc's ScAddInListener keeps the volatile alive; so does this test.
    uno::Reference<sheet::XVolatileResult> xKeep;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=transient"_ustr, {}) >>= xKeep);
    const OUString sId = takeLastEmit().id;
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(sId, u"Python compute timed out"_ustr));

    for (int i = 0; i < 10; ++i)
        mxPy->getPy(cellA1(), {}, u"result=transient"_ustr, {});
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    pythoncompute_set_retry_ms_for_tests(0);
    uno::Reference<sheet::XVolatileResult> xKeep2;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=transient2"_ustr, {}) >>= xKeep2);
    const OUString sId2 = takeLastEmit().id;
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(sId2, u"x"_ustr));
    mxPy->getPy(cellA1(), {}, u"result=transient2"_ustr, {});
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
}

CPPUNIT_TEST_FIXTURE(Test, test_completeWithValidIdButMalformedResult)
{
    // K-1: the id decodes but a later field does not (a lone surrogate). The pending cell
    // finishes #VALUE! at once; it does not stay #BUSY! (no other reply will come).
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=lone"_ustr, {}) >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    const OUString sId = takeEmittedId();
    CPPUNIT_ASSERT_EQUAL(1, completeStr(reply(sId, R"("status":"ok","result":"\uD83D")")));
    double f = 0;
    CPPUNIT_ASSERT(xLis->last() >>= f);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(f));
}

CPPUNIT_TEST_FIXTURE(Test, test_getPyBusyUntilFinish)
{
    // Waiting is the Busy error; a finished result that is the text "#BUSY!" is that text.
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result='#BUSY!'"_ustr, {}) >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    double fBusy = 0;
    CPPUNIT_ASSERT(xLis->last() >>= fBusy);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, GetDoubleErrorValue(fBusy));

    const OUString sId = takeEmittedId();
    CPPUNIT_ASSERT_EQUAL(1, completeOk(sId, u"#BUSY!"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, xLis->last().get<OUString>());
}

CPPUNIT_TEST_FIXTURE(Test, test_completeTriState)
{
    CPPUNIT_ASSERT_EQUAL(-1, pythoncompute_complete(nullptr, 0));
    CPPUNIT_ASSERT_EQUAL(-1, completeStr("not json"));
    CPPUNIT_ASSERT_EQUAL(0, completeOk(u"py-999999"_ustr, 1));
}

CPPUNIT_TEST_FIXTURE(Test, test_malformedAndDeepResultIsCached)
{
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=deep"_ustr, {}) >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    const OUString sId = takeLastEmit().id;
    std::string deep(100000, '[');
    deep += std::string(100000, ']');
    CPPUNIT_ASSERT_EQUAL(1, completeStr(reply(sId, "\"status\":\"ok\",\"result\":" + deep)));
    double f = 0;
    CPPUNIT_ASSERT(xLis->last() >>= f);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(f));

    // A reply that cannot be parsed is deterministic: cached, never resent.
    pythoncompute_set_retry_ms_for_tests(0);
    uno::Reference<sheet::XVolatileResult> xAgain;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=deep"_ustr, {}) >>= xAgain);
    CPPUNIT_ASSERT_EQUAL(xVol.get(), xAgain.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());
}

OUString oversizeCode(int nBytes)
{
    return OUString::Concat("result='") + RepeatedUChar(u'x', nBytes) + "'";
}

CPPUNIT_TEST_FIXTURE(Test, test_oversizeRequestIsValueError)
{
    constexpr int kOversizeRequestBytes = 4096;
    pythoncompute_set_max_payload_bytes(1024);
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, oversizeCode(kOversizeRequestBytes), {}) >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    double f = 0;
    CPPUNIT_ASSERT(xLis->last() >>= f);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(f));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    // The cell can say why: the AddIn refused the request.
    CPPUNIT_ASSERT(!detailOf(xVol).Reason.isEmpty());

    // Transient: a cap raised later (the kit installs after a load-time recalc) lets it go.
    pythoncompute_set_max_payload_bytes(2 * kOversizeRequestBytes);
    pythoncompute_set_retry_ms_for_tests(0);
    mxPy->getPy(cellA1(), {}, oversizeCode(kOversizeRequestBytes), {});
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    takeLastEmit();

    // The payload cap counts code (11 bytes) plus data JSON (1 byte), excluding id and framing.
    // A cap of 11 should refuse and 12 should queue.
    pythoncompute_set_max_payload_bytes(11);
    mxPy->getPy(cellA1(), {}, u"result=data"_ustr, { cpo::uno::Any(7.0) });
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    pythoncompute_set_max_payload_bytes(12);
    mxPy->getPy(cellA1(), {}, u"result=data"_ustr, { cpo::uno::Any(7.0) });
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
}

// Past 64 x max_payload_bytes (at least 1 GiB) of held requests, a new request should fail
// with transient #N/A and retry once a result frees room after the retry window.
CPPUNIT_TEST_FIXTURE(Test, test_heldBytesBackstopFailsTransient)
{
    const OUString sPad = OUString::createFromAscii(std::string(1000, 'x'));
    auto code = [&](int i) -> OUString { return "result=" + OUString::number(100 + i) + "#" + sPad; };
    mxPy->getPy(cellA1(), {}, code(0), {});
    const TakenRequest aFirst = takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(1, completeOk(aFirst.id, 1));
    pythoncompute_set_min_held_bytes_for_tests(0); // test the derived part
    // Each request counts its code plus per-request overhead, fitting 64 requests exactly.
    pythoncompute_set_max_payload_bytes(static_cast<sal_Int64>(aFirst.code.size())
                                        + co::pythoncompute::kRequestOverheadBytes);
    pythoncompute_set_retry_ms_for_tests(0);

    std::vector<uno::Reference<sheet::XVolatileResult>> aKeep;
    for (int i = 1; i <= 64; ++i)
    {
        uno::Reference<sheet::XVolatileResult> xVol;
        CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, code(i), {}) >>= xVol);
        aKeep.push_back(xVol);
    }
    CPPUNIT_ASSERT_EQUAL(64, pythoncompute_queued_count_for_tests());

    uno::Reference<sheet::XVolatileResult> xOver;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, code(65), {}) >>= xOver);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xOver->addResultListener(xLis);
    CPPUNIT_ASSERT_EQUAL(cpo::uno::TypeClass_VOID, xLis->last().getValueTypeClass()); // #N/A
    CPPUNIT_ASSERT_EQUAL(64, pythoncompute_queued_count_for_tests());
    // The #N/A says why, so Calc can show it.
    CPPUNIT_ASSERT(!detailOf(xOver).Reason.isEmpty());

    // One result frees room: the retry is queued.
    const OUString sOne = takeLastEmit().id; // hands off 16, last of them
    CPPUNIT_ASSERT_EQUAL(1, completeOk(sOne, 1));
    uno::Reference<sheet::XVolatileResult> xRetry;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, code(65), {}) >>= xRetry);
    CPPUNIT_ASSERT(xRetry != xOver);
    CPPUNIT_ASSERT_EQUAL(64 - 16 + 1, pythoncompute_queued_count_for_tests());
}

CPPUNIT_TEST_FIXTURE(Test, test_handOffBudgetHoldsRequestsUntilResults)
{
    // The kit gets requests while those it holds total at most 16 x max_payload_bytes.
    // The rest wait (#BUSY!, never refused) and go, oldest first, as results come.
    const OUString sPad = OUString::createFromAscii(std::string(400, 'x'));
    auto code = [&](int i) -> OUString { return "result=" + OUString::number(10 + i) + "#" + sPad; };
    mxPy->getPy(cellA1(), {}, code(0), {});
    const TakenRequest aFirst = takeLastEmit();
    const sal_Int64 nSize = static_cast<sal_Int64>(aFirst.code.size());
    CPPUNIT_ASSERT_EQUAL(1, completeOk(aFirst.id, 1));
    // With per-request overhead included, 16 requests fit and a 17th waits.
    pythoncompute_set_max_payload_bytes(nSize + co::pythoncompute::kRequestOverheadBytes);
    pythoncompute_set_wakeup(testWakeup);

    std::vector<uno::Reference<sheet::XVolatileResult>> aKeep;
    for (int i = 1; i <= 20; ++i)
    {
        uno::Reference<sheet::XVolatileResult> xVol;
        CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, code(i), {}) >>= xVol);
        aKeep.push_back(xVol);
    }

    // An undelivered batch gives its reservation back.
    g_nRefuseAfter = 0;
    takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(20, pythoncompute_queued_count_for_tests());
    g_nRefuseAfter = -1;

    takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(size_t(16), g_aTaken.size());
    CPPUNIT_ASSERT_EQUAL(4, pythoncompute_queued_count_for_tests());
    const std::vector<TakenRequest> aHeld = g_aTaken;
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty()); // nothing more until a result

    // A result frees room for exactly one more: the oldest waiting one, after a wakeup.
    const int nWakeups = g_nWakeups;
    CPPUNIT_ASSERT_EQUAL(1, completeOk(aHeld[0].id, 1));
    CPPUNIT_ASSERT_EQUAL(nWakeups + 1, g_nWakeups);
    CPPUNIT_ASSERT_EQUAL(code(17), OUString::fromUtf8(takeLastEmit().code));
    CPPUNIT_ASSERT_EQUAL(size_t(1), g_aTaken.size());

    // An error result frees room too.
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(aHeld[1].id, u"x"_ustr));
    CPPUNIT_ASSERT_EQUAL(code(18), OUString::fromUtf8(takeLastEmit().code));
    CPPUNIT_ASSERT_EQUAL(2, pythoncompute_queued_count_for_tests());
}

class ThrowingResultListener final : public cppu::WeakImplHelper<sheet::XResultListener>
{
public:
    int m_nCalls = 0;
    void modified(const sheet::ResultEvent&) override
    {
        if (++m_nCalls > 1)
            throw std::runtime_error("listener");
    }
    void disposing(const lang::EventObject&) override {}
};

CPPUNIT_TEST_FIXTURE(Test, test_throwingListenerDoesNotStarveOthers)
{
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=lis"_ustr, {}) >>= xVol);
    rtl::Reference<ThrowingResultListener> xBad(new ThrowingResultListener);
    rtl::Reference<CapturingResultListener> xGood(new CapturingResultListener);
    xVol->addResultListener(xBad);
    xVol->addResultListener(xGood);
    const OUString sId = takeLastEmit().id;
    CPPUNIT_ASSERT_EQUAL(1, completeOk(sId, 5));
    double f = 0;
    CPPUNIT_ASSERT(xGood->last() >>= f);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(5.0, f, 1e-12);
}

CPPUNIT_TEST_FIXTURE(Test, test_requestIdsUnique)
{

    std::set<OUString> aIds;
    constexpr int nCount = 64;
    for (int i = 0; i < nCount; ++i)
    {
        // Distinct code → distinct cache keys so each call still emits.
        const OUString sCode = "result=" + OUString::number(static_cast<sal_Int32>(i));
        cpo::uno::Any aRet = mxPy->getPy(cellA1(), {}, sCode, {});
        uno::Reference<sheet::XVolatileResult> xVol;
        CPPUNIT_ASSERT(aRet >>= xVol);
        CPPUNIT_ASSERT(xVol.is());

        const TakenRequest emitted = takeLastEmit();
        CPPUNIT_ASSERT(!emitted.id.isEmpty());
        const OUString sId = emitted.id;
        CPPUNIT_ASSERT(!sId.isEmpty());
        CPPUNIT_ASSERT_MESSAGE("duplicate request id", aIds.insert(sId).second);
    }
    CPPUNIT_ASSERT_EQUAL(static_cast<size_t>(nCount), aIds.size());
}

CPPUNIT_TEST_FIXTURE(Test, test_volatileIdentitySameArgs)
{
    const auto claimCell0 = [](const uno::Reference<sheet::XVolatileResult>& xVol) {
        const uno::Reference<org::collaboraoffice::sheet::XVolatileResultClaim> xClaim(
            xVol, uno::UNO_QUERY_THROW);
        return xClaim->claim(table::CellAddress(0, 0, 0));
    };

    cpo::uno::Any aRet1 = mxPy->getPy(cellA1(), {}, u"result=identity"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol1;
    CPPUNIT_ASSERT(aRet1 >>= xVol1);
    CPPUNIT_ASSERT(xVol1.is());
    CPPUNIT_ASSERT(!claimCell0(xVol1));
    const TakenRequest emit1 = takeLastEmit();
    CPPUNIT_ASSERT(!emit1.id.isEmpty());

    cpo::uno::Any aRet2 = mxPy->getPy(cellA1(), {}, u"result=identity"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol2;
    CPPUNIT_ASSERT(aRet2 >>= xVol2);
    CPPUNIT_ASSERT(xVol2.is());
    CPPUNIT_ASSERT_EQUAL(xVol1.get(), xVol2.get());
    CPPUNIT_ASSERT(!claimCell0(xVol2));
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    // Isolated (the default): even after the result finishes, claiming it never reruns.
    CPPUNIT_ASSERT_EQUAL(1, completeOk(emit1.id, 1));
    for (int i = 0; i < 3; ++i)
    {
        cpo::uno::Any aRetAgain = mxPy->getPy(cellA1(), {}, u"result=identity"_ustr, {});
        uno::Reference<sheet::XVolatileResult> xVolAgain;
        CPPUNIT_ASSERT(aRetAgain >>= xVolAgain);
        CPPUNIT_ASSERT_EQUAL(xVol1.get(), xVolAgain.get());
        CPPUNIT_ASSERT(!claimCell0(xVolAgain));
    }
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    cpo::uno::Sequence<cpo::uno::Any> aData{ cpo::uno::Any(sal_Int32(7)) };
    cpo::uno::Any aRet3 = mxPy->getPy(cellA1(), {}, u"result=identity"_ustr, aData);
    uno::Reference<sheet::XVolatileResult> xVol3;
    CPPUNIT_ASSERT(aRet3 >>= xVol3);
    CPPUNIT_ASSERT(xVol3.is());
    CPPUNIT_ASSERT(xVol3.get() != xVol1.get());
    CPPUNIT_ASSERT(!claimCell0(xVol3));
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
}

// Code should stay raw UTF-8 without escaping quotes, backslashes, newlines, or non-ASCII.
CPPUNIT_TEST_FIXTURE(Test, test_requestCodeIsRawUtf8)
{
    mxPy->getPy(cellA1(), {}, u"s = \"id\"\nresult = s + '\\\\\u00e9'"_ustr, {});
    CPPUNIT_ASSERT_EQUAL(std::string("s = \"id\"\nresult = s + '\\\\\xC3\xA9'"),
                         takeLastEmit().code);
}

// An empty data argument should send null data and differ from omitting the data argument.
CPPUNIT_TEST_FIXTURE(Test, test_requestKeyDistinguishesNullAndNoData)
{
    uno::Reference<sheet::XVolatileResult> xNull;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=x"_ustr, { cpo::uno::Any() }) >>= xNull);
    const TakenRequest aNull = takeLastEmit();
    CPPUNIT_ASSERT(!aNull.id.isEmpty());
    CPPUNIT_ASSERT(aNull.hasData);
    CPPUNIT_ASSERT_EQUAL(std::string("null"), aNull.data);

    uno::Reference<sheet::XVolatileResult> xNone;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=x"_ustr, {}) >>= xNone);
    const TakenRequest aNone = takeLastEmit();
    CPPUNIT_ASSERT(!aNone.id.isEmpty());
    CPPUNIT_ASSERT(!aNone.hasData);
    CPPUNIT_ASSERT(xNull.get() != xNone.get());
}

// Concatenated code and data bytes that match another call's code should not collide in cache.
CPPUNIT_TEST_FIXTURE(Test, test_requestKeySeparatesCodeFromData)
{
    uno::Reference<sheet::XVolatileResult> xJoined;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=1null"_ustr, {}) >>= xJoined);
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());

    uno::Reference<sheet::XVolatileResult> xSplit;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=1"_ustr, { cpo::uno::Any() }) >>= xSplit);
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
    CPPUNIT_ASSERT(xJoined.get() != xSplit.get());
}

CPPUNIT_TEST_FIXTURE(Test, test_paramCacheIdentityUnderPressure)
{
    // Pruning (each time the cache doubles) must never evict a live entry: AddIn.idl
    // "same params -> same object". 257 keys pass several prunes.

    constexpr int nKeys = 257;
    std::vector<uno::Reference<sheet::XVolatileResult>> aHeld;
    aHeld.reserve(nKeys);
    uno::Reference<sheet::XVolatileResult> xFirst;
    for (int i = 0; i < nKeys; ++i)
    {
        const OUString sCode = "result=pressure_" + OUString::number(static_cast<sal_Int32>(i));
        cpo::uno::Any aRet = mxPy->getPy(cellA1(), {}, sCode, {});
        uno::Reference<sheet::XVolatileResult> xVol;
        CPPUNIT_ASSERT(aRet >>= xVol);
        CPPUNIT_ASSERT(xVol.is());
        // Distinct args -> a fresh emit each time (no cache hit).
        CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
        if (i == 0)
            xFirst = xVol;
        aHeld.push_back(xVol);
    }

    // The earliest key is still referenced: same object, and no duplicate emit.
    cpo::uno::Any aRet0 = mxPy->getPy(cellA1(), {}, u"result=pressure_0"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol0;
    CPPUNIT_ASSERT(aRet0 >>= xVol0);
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), xVol0.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());
}

CPPUNIT_TEST_FIXTURE(Test, test_paramCacheDropsLapsedWeak)
{
    // Once the request has finished and no cell holds the volatile, the weak
    // lapses and the same params allocate a fresh object + re-emit.

    {
        cpo::uno::Any aRet = mxPy->getPy(cellA1(), {}, u"result=lapse"_ustr, {});
        uno::Reference<sheet::XVolatileResult> xVol;
        CPPUNIT_ASSERT(aRet >>= xVol);
        CPPUNIT_ASSERT(xVol.is());
        const TakenRequest emitted = takeLastEmit();
        CPPUNIT_ASSERT(!emitted.id.isEmpty());

        // Complete the request so the pending map drops its strong reference;
        // an in-flight #BUSY! volatile is deliberately kept alive until then.
        CPPUNIT_ASSERT_EQUAL(1, completeOk(emitted.id, 1));
    }

    // Cell reference dropped + request finished -> weak lapses; same params
    // miss the cache and re-emit a fresh request.
    cpo::uno::Any aRet2 = mxPy->getPy(cellA1(), {}, u"result=lapse"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol2;
    CPPUNIT_ASSERT(aRet2 >>= xVol2);
    CPPUNIT_ASSERT(xVol2.is());
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
}

// Cell position cache key and hard recalc

// Identical calls at different positions (sheet, col, row, or sentinel) should get
// separate results and requests.
CPPUNIT_TEST_FIXTURE(Test, test_cacheKeyIncludesCellPosition)
{
    const table::CellAddress aCells[] = {
        table::CellAddress(0, 0, 0),
        table::CellAddress(0, 0, 1),
        table::CellAddress(0, 1, 0),
        table::CellAddress(1, 0, 0),
        table::CellAddress(-1, -1, -1),
    };
    std::vector<uno::Reference<sheet::XVolatileResult>> aVols;
    for (const table::CellAddress& rCell : aCells)
    {
        uno::Reference<sheet::XVolatileResult> xVol;
        CPPUNIT_ASSERT(mxPy->getPy(rCell, {}, u"result=rand"_ustr, {}) >>= xVol);
        CPPUNIT_ASSERT(xVol.is());
        CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
        for (const auto& xPrev : aVols)
            CPPUNIT_ASSERT(xVol.get() != xPrev.get());
        aVols.push_back(xVol);
    }

    // Repeating the same call at the first cell should hit its cache entry.
    uno::Reference<sheet::XVolatileResult> xAgain;
    CPPUNIT_ASSERT(mxPy->getPy(aCells[0], {}, u"result=rand"_ustr, {}) >>= xAgain);
    CPPUNIT_ASSERT_EQUAL(aVols[0].get(), xAgain.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    // Two distinct formulas in the same cell should stay cached independently.
    uno::Reference<sheet::XVolatileResult> xOtherCall;
    CPPUNIT_ASSERT(mxPy->getPy(aCells[0], {}, u"result=other"_ustr, {}) >>= xOtherCall);
    CPPUNIT_ASSERT(xOtherCall.get() != aVols[0].get());
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
    uno::Reference<sheet::XVolatileResult> xFirstStillCached;
    CPPUNIT_ASSERT(mxPy->getPy(aCells[0], {}, u"result=rand"_ustr, {}) >>= xFirstStillCached);
    CPPUNIT_ASSERT_EQUAL(aVols[0].get(), xFirstStillCached.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());
}

// Hard recalculation should invalidate only matching sheets, reuse the result object,
// and defer the #BUSY! update without overwriting a reply that arrives first.
CPPUNIT_TEST_FIXTURE(Test, test_hardRecalcInvalidatesAndReusesVolatile)
{
    // Complete one cell on sheet 0 and one on sheet 1.
    const table::CellAddress aSheet0A1(0, 0, 0);
    const table::CellAddress aSheet1A1(1, 0, 0);

    uno::Reference<sheet::XVolatileResult> xVol0;
    CPPUNIT_ASSERT(mxPy->getPy(aSheet0A1, {}, u"result=1"_ustr, {}) >>= xVol0);
    rtl::Reference<CapturingResultListener> xLis0(new CapturingResultListener);
    xVol0->addResultListener(xLis0);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 10));

    uno::Reference<sheet::XVolatileResult> xVol1;
    CPPUNIT_ASSERT(mxPy->getPy(aSheet1A1, {}, u"result=1"_ustr, {}) >>= xVol1);
    rtl::Reference<CapturingResultListener> xLis1(new CapturingResultListener);
    xVol1->addResultListener(xLis1);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 20));

    uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHard0(
        xVol0, uno::UNO_QUERY);
    uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHard1(
        xVol1, uno::UNO_QUERY);
    CPPUNIT_ASSERT(xHard0.is());
    CPPUNIT_ASSERT(xHard1.is());

    // Hard-recalculating sheet 1 should leave sheet 0 cached.
    xHard0->invalidateForHardRecalc(1);
    uno::Reference<sheet::XVolatileResult> xStill0;
    CPPUNIT_ASSERT(mxPy->getPy(aSheet0A1, {}, u"result=1"_ustr, {}) >>= xStill0);
    CPPUNIT_ASSERT_EQUAL(xVol0.get(), xStill0.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    // Hard-recalculating sheet 1 should reuse its result object and defer #BUSY! until the event
    // loop runs or the kit drains.
    xHard1->invalidateForHardRecalc(1);
    uno::Reference<sheet::XVolatileResult> xRerun1;
    CPPUNIT_ASSERT(mxPy->getPy(aSheet1A1, {}, u"result=1"_ustr, {}) >>= xRerun1);
    CPPUNIT_ASSERT_EQUAL(xVol1.get(), xRerun1.get());
    // Before deferred events run, only the initial Busy and 20 were delivered.
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis1->count());

    Scheduler::ProcessEventsToIdle();
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), xLis1->count());
    double fBusy = 0.0;
    CPPUNIT_ASSERT(xLis1->last() >>= fBusy);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, GetDoubleErrorValue(fBusy));
    // Draining after the event ran should not notify again.
    const OUString sRerunId1 = takeEmittedId();
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), xLis1->count());

    CPPUNIT_ASSERT_EQUAL(1, completeOk(sRerunId1, 25));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(4), xLis1->count());
    double fVal1 = 0.0;
    CPPUNIT_ASSERT(xLis1->last() >>= fVal1);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(25.0, fVal1, 1e-12);

    // Full hard recalculation (-1) invalidates sheet 0. Draining notifies #BUSY!, and the reply
    // that follows should still win over any later deferred #BUSY!.
    xHard0->invalidateForHardRecalc(-1);
    uno::Reference<sheet::XVolatileResult> xRerun0;
    CPPUNIT_ASSERT(mxPy->getPy(aSheet0A1, {}, u"result=1"_ustr, {}) >>= xRerun0);
    CPPUNIT_ASSERT_EQUAL(xVol0.get(), xRerun0.get());
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 99));
    Scheduler::ProcessEventsToIdle();
    double fVal0 = 0.0;
    CPPUNIT_ASSERT(xLis0->last() >>= fVal0);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(99.0, fVal0, 1e-12);
}

// Hard recalculation while pending should queue a rerun only after the first reply finishes,
// and should bypass the retry window on a transient error.
CPPUNIT_TEST_FIXTURE(Test, test_hardRecalcWhilePendingAndOnTransientError)
{
    const table::CellAddress aA1(0, 0, 0);
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(aA1, {}, u"result=pend"_ustr, {}) >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    const OUString sId1 = takeEmittedId();

    uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHard(
        xVol, uno::UNO_QUERY_THROW);
    xHard->invalidateForHardRecalc(-1);

    uno::Reference<sheet::XVolatileResult> xSamePending;
    CPPUNIT_ASSERT(mxPy->getPy(aA1, {}, u"result=pend"_ustr, {}) >>= xSamePending);
    CPPUNIT_ASSERT_EQUAL(xVol.get(), xSamePending.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    CPPUNIT_ASSERT_EQUAL(1, completeOk(sId1, 1));
    uno::Reference<sheet::XVolatileResult> xRerun;
    CPPUNIT_ASSERT(mxPy->getPy(aA1, {}, u"result=pend"_ustr, {}) >>= xRerun);
    CPPUNIT_ASSERT_EQUAL(xVol.get(), xRerun.get());
    const OUString sId2 = takeEmittedId();
    CPPUNIT_ASSERT(sId1 != sId2);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(sId2, 2));
    double fVal = 0.0;
    CPPUNIT_ASSERT(xLis->last() >>= fVal);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, fVal, 1e-12);

    // Hard recalculation should bypass the transient-error retry window.
    const table::CellAddress aA2(0, 0, 1);
    uno::Reference<sheet::XVolatileResult> xVolErr;
    CPPUNIT_ASSERT(mxPy->getPy(aA2, {}, u"result=err"_ustr, {}) >>= xVolErr);
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(takeEmittedId(), u"timeout"_ustr));
    mxPy->getPy(aA2, {}, u"result=err"_ustr, {});
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHardErr(
        xVolErr, uno::UNO_QUERY_THROW);
    xHardErr->invalidateForHardRecalc(0);
    uno::Reference<sheet::XVolatileResult> xErrRerun;
    CPPUNIT_ASSERT(mxPy->getPy(aA2, {}, u"result=err"_ustr, {}) >>= xErrRerun);
    CPPUNIT_ASSERT_EQUAL(xVolErr.get(), xErrRerun.get());
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
}

// Hard-recalculating a superseded result object should not invalidate the newer cached entry.
CPPUNIT_TEST_FIXTURE(Test, test_hardRecalcIgnoresSupersededVolatile)
{
    pythoncompute_set_retry_ms_for_tests(0);
    const table::CellAddress aA3(0, 0, 2);
    uno::Reference<sheet::XVolatileResult> xOldVol;
    CPPUNIT_ASSERT(mxPy->getPy(aA3, {}, u"result=stale"_ustr, {}) >>= xOldVol);
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(takeEmittedId(), u"timeout"_ustr));
    uno::Reference<sheet::XVolatileResult> xNewVol;
    CPPUNIT_ASSERT(mxPy->getPy(aA3, {}, u"result=stale"_ustr, {}) >>= xNewVol);
    CPPUNIT_ASSERT(xNewVol.get() != xOldVol.get());
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 7));

    uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHardOld(
        xOldVol, uno::UNO_QUERY_THROW);
    xHardOld->invalidateForHardRecalc(-1);
    uno::Reference<sheet::XVolatileResult> xStillNew;
    CPPUNIT_ASSERT(mxPy->getPy(aA3, {}, u"result=stale"_ustr, {}) >>= xStillNew);
    CPPUNIT_ASSERT_EQUAL(xNewVol.get(), xStillNew.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());
}

CPPUNIT_TEST_FIXTURE(Test, test_anyToJsonFragment_scalars)
{
    CPPUNIT_ASSERT_EQUAL(u"null"_ustr, dataJson(cpo::uno::Any()));
    CPPUNIT_ASSERT_EQUAL(u"true"_ustr, dataJson(cpo::uno::Any(true)));
    CPPUNIT_ASSERT_EQUAL(u"false"_ustr, dataJson(cpo::uno::Any(false)));
    CPPUNIT_ASSERT_EQUAL(u"42"_ustr, dataJson(cpo::uno::Any(sal_Int32(42))));
    CPPUNIT_ASSERT_EQUAL(u"\"hi\""_ustr, dataJson(cpo::uno::Any(u"hi"_ustr)));
    CPPUNIT_ASSERT_EQUAL(u"\"\""_ustr, dataJson(cpo::uno::Any(u""_ustr)));
}

// 64-bit signed and unsigned integers should serialize accurately instead of becoming 0.
CPPUNIT_TEST_FIXTURE(Test, test_anyToJsonFragment_64BitIntegers)
{
    CPPUNIT_ASSERT_EQUAL(u"42"_ustr, dataJson(cpo::uno::Any(sal_Int64(42))));
    CPPUNIT_ASSERT_EQUAL(u"-7"_ustr, dataJson(cpo::uno::Any(sal_Int64(-7))));
    CPPUNIT_ASSERT_EQUAL(u"4000000000"_ustr, dataJson(cpo::uno::Any(sal_uInt64(4000000000))));
}

CPPUNIT_TEST_FIXTURE(Test, test_anyToJsonFragment_escapesAndNonFinite)
{
    CPPUNIT_ASSERT_EQUAL(u"\"a\\\"b\""_ustr, dataJson(cpo::uno::Any(u"a\"b"_ustr)));
    CPPUNIT_ASSERT_EQUAL(u"\"a\\nb\""_ustr, dataJson(cpo::uno::Any(u"a\nb"_ustr)));
    CPPUNIT_ASSERT_EQUAL(u"\"\\u0001\""_ustr, dataJson(cpo::uno::Any(OUString(u'\x0001'))));

    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    CPPUNIT_ASSERT_EQUAL(u"null"_ustr, dataJson(cpo::uno::Any(nan)));
    CPPUNIT_ASSERT_EQUAL(u"null"_ustr, dataJson(cpo::uno::Any(inf)));
    CPPUNIT_ASSERT_EQUAL(u"null"_ustr, dataJson(cpo::uno::Any(-inf)));
}

CPPUNIT_TEST_FIXTURE(Test, test_anyToJsonFragment_grids)
{
    cpo::uno::Sequence<cpo::uno::Any> aFlat{ cpo::uno::Any(1.0), cpo::uno::Any(2.0),
                                             cpo::uno::Any(3.0) };
    // tools::JsonWriter inserts spaces after [ and commas.
    CPPUNIT_ASSERT_EQUAL(u"[ 1, 2, 3]"_ustr, dataJson(cpo::uno::Any(aFlat)));

    // Typed matrix / vector paths: a flat sequence is a flat list, and a typed grid is a list
    // of rows like an Any grid, so a 1×N row and an N×1 column keep their orientation.
    cpo::uno::Sequence<double> aDRow{ 1.0, 2.0, 3.0 };
    CPPUNIT_ASSERT_EQUAL(u"[ 1, 2, 3]"_ustr, dataJson(cpo::uno::Any(aDRow)));

    cpo::uno::Sequence<cpo::uno::Sequence<double>> aDRowGrid{
        cpo::uno::Sequence<double>{ 1.0, 2.0, 3.0 },
    };
    CPPUNIT_ASSERT_EQUAL(u"[ [ 1, 2, 3]]"_ustr, dataJson(cpo::uno::Any(aDRowGrid)));

    cpo::uno::Sequence<cpo::uno::Sequence<double>> aDColGrid{
        cpo::uno::Sequence<double>{ 1.0 },
        cpo::uno::Sequence<double>{ 2.0 },
        cpo::uno::Sequence<double>{ 3.0 },
    };
    CPPUNIT_ASSERT_EQUAL(u"[ [ 1], [ 2], [ 3]]"_ustr, dataJson(cpo::uno::Any(aDColGrid)));

    cpo::uno::Sequence<cpo::uno::Sequence<double>> aDGrid{
        cpo::uno::Sequence<double>{ 1.0, 2.0 },
        cpo::uno::Sequence<double>{ 3.0, 4.0 },
    };
    CPPUNIT_ASSERT_EQUAL(u"[ [ 1, 2], [ 3, 4]]"_ustr, dataJson(cpo::uno::Any(aDGrid)));

    // Calc ranges are Sequence<Sequence<Any>> — must not emit null. Every range is a list of
    // rows, so a row and a column differ.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aRowGrid{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(2.0),
                                           cpo::uno::Any(3.0) }
    };
    cpo::uno::Any aRowAny;
    aRowAny <<= aRowGrid;
    CPPUNIT_ASSERT_EQUAL(u"[ [ 1, 2, 3]]"_ustr, dataJson(aRowAny));

    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aColGrid{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(2.0) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(3.0) },
    };
    cpo::uno::Any aColAny;
    aColAny <<= aColGrid;
    CPPUNIT_ASSERT_EQUAL(u"[ [ 1], [ 2], [ 3]]"_ustr, dataJson(aColAny));

    // A 1×1 range is a grid too, unlike a bare value.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aOneCellGrid{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(5.0) },
    };
    CPPUNIT_ASSERT_EQUAL(u"[ [ 5]]"_ustr, dataJson(cpo::uno::Any(aOneCellGrid)));

    // 2×2 mixed Any grid (production Calc shape).
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aAnyGrid{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(2.0) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(3.0), cpo::uno::Any(4.0) },
    };
    cpo::uno::Any aGridAny;
    aGridAny <<= aAnyGrid;
    CPPUNIT_ASSERT_EQUAL(u"[ [ 1, 2], [ 3, 4]]"_ustr, dataJson(aGridAny));
}

CPPUNIT_TEST_FIXTURE(Test, test_buildExecuteRequestJson)
{
    using co::pythoncompute::buildDataJson;

    auto parseJson = [](const std::string& rJson) {
        std::stringstream aStream{ rJson };
        boost::property_tree::ptree aTree;
        boost::property_tree::read_json(aStream, aTree);
        return aTree;
    };

    CPPUNIT_ASSERT_EQUAL(std::string(), buildDataJson({}));

    cpo::uno::Sequence<cpo::uno::Any> aTwo{ cpo::uno::Any(1.0), cpo::uno::Any(2.0) };
    const boost::property_tree::ptree aTwoTree = parseJson(buildDataJson(aTwo));
    CPPUNIT_ASSERT_EQUAL(size_t(2), aTwoTree.size());
    auto itTwo = aTwoTree.begin();
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, itTwo->second.get_value<double>(), 1e-12);
    ++itTwo;
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, itTwo->second.get_value<double>(), 1e-12);

    // The nth element of the array node rArray.
    auto nth = [](const boost::property_tree::ptree& rArray,
                  size_t n) -> const boost::property_tree::ptree& {
        auto it = rArray.begin();
        std::advance(it, n);
        return it->second;
    };

    // Multiple AddIn ranges → JSON array of grids, each still a list of rows.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aRangeA{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(2.0) },
    };
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aRangeB{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(3.0) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(4.0) },
    };
    cpo::uno::Sequence<cpo::uno::Any> aTwoRanges{ cpo::uno::Any(aRangeA), cpo::uno::Any(aRangeB) };
    const boost::property_tree::ptree aMultiTree = parseJson(buildDataJson(aTwoRanges));
    CPPUNIT_ASSERT_EQUAL(size_t(2), aMultiTree.size());
    // Range A is one row of two, range B two rows of one.
    const boost::property_tree::ptree& rGridA = nth(aMultiTree, 0);
    CPPUNIT_ASSERT_EQUAL(size_t(1), rGridA.size());
    CPPUNIT_ASSERT_EQUAL(size_t(2), nth(rGridA, 0).size());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, nth(nth(rGridA, 0), 0).get_value<double>(), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, nth(nth(rGridA, 0), 1).get_value<double>(), 1e-12);
    const boost::property_tree::ptree& rGridB = nth(aMultiTree, 1);
    CPPUNIT_ASSERT_EQUAL(size_t(2), rGridB.size());
    CPPUNIT_ASSERT_EQUAL(size_t(1), nth(rGridB, 0).size());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.0, nth(nth(rGridB, 0), 0).get_value<double>(), 1e-12);
    CPPUNIT_ASSERT_EQUAL(size_t(1), nth(rGridB, 1).size());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(4.0, nth(nth(rGridB, 1), 0).get_value<double>(), 1e-12);

    // A single cell or literal is a bare value, so a mixed list holds bare values and nested
    // grids, and the service makes each item its own input.
    cpo::uno::Sequence<cpo::uno::Any> aMixed{ cpo::uno::Any(5.0), cpo::uno::Any(aRangeA) };
    const boost::property_tree::ptree aMixedTree = parseJson(buildDataJson(aMixed));
    CPPUNIT_ASSERT_EQUAL(size_t(2), aMixedTree.size());
    CPPUNIT_ASSERT_EQUAL(size_t(0), nth(aMixedTree, 0).size());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(5.0, nth(aMixedTree, 0).get_value<double>(), 1e-12);
    const boost::property_tree::ptree& rMixedGrid = nth(aMixedTree, 1);
    CPPUNIT_ASSERT_EQUAL(size_t(1), rMixedGrid.size());
    CPPUNIT_ASSERT_EQUAL(size_t(2), nth(rMixedGrid, 0).size());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, nth(nth(rMixedGrid, 0), 0).get_value<double>(), 1e-12);
}

CPPUNIT_TEST_FIXTURE(Test, test_jsonRejectsInvalidUtf8)
{
    using co::pythoncompute::jsonResultToAny;
    // Overlong NUL, a UTF-16 surrogate, and a code point above U+10FFFF.
    for (const char* pBad : { "\xC0\x80", "\xED\xA0\x80", "\xF4\x90\x80\x80" })
    {
        const std::string sJson
            = std::string(R"({"id":"1","status":"error","error":"x)") + pBad + "\"}";
        CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(sJson).eKind);
    }
    // An overlong NUL should be rejected in the result, a key, or an unknown member's string.
    for (const char* pJson : { "{\"id\":\"1\",\"result\":\"\xC0\x80\"}",
                               "{\"id\":\"1\",\"result\":1,\"\xC0\x80\":0}",
                               "{\"id\":\"1\",\"result\":1,\"stdout\":\"\xC0\x80\"}" })
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pJson, ResultKind::ServiceError,
                                     jsonResultToAny(pJson).eKind);
    // Reject invalid UTF-8 in an images string even beside a valid image.
    {
        tools::JsonWriter aWriter;
        aWriter.put("id", "1");
        {
            auto aImages = aWriter.startArray("images");
            auto aEntry = aWriter.startStruct();
            aWriter.put("format", "\xC0\x80");
            aWriter.put("data_b64", kPngTallB64);
        }
        CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError,
                             jsonResultToAny(aWriter.finishAndGetAsStdString()).eKind);
    }
    // Valid multi-byte text still parses.
    const ReplyResult aValid = jsonResultToAny(
        "{\"id\":\"1\",\"status\":\"error\",\"error\":\"\xC3\xA9\xF0\x9F\x98\x80\"}");
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aValid.eKind);
    CPPUNIT_ASSERT_EQUAL(OUString::fromUtf8("\xC3\xA9\xF0\x9F\x98\x80"), aValid.sError);
}

CPPUNIT_TEST_FIXTURE(Test, test_jsonResultToAny)
{
    // Check both result kind and cell value for each reply shape.
    using co::pythoncompute::jsonResultToAny;

    ReplyResult aRes;
    double fErr = 0.0;
    OUString s;

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":3.5})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    double f = 0.0;
    CPPUNIT_ASSERT(aRes.aValue >>= f);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.5, f, 1e-12);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":true})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    bool b = false;
    CPPUNIT_ASSERT(aRes.aValue >>= b);
    CPPUNIT_ASSERT(b);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":false})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= b);
    CPPUNIT_ASSERT(!b);

    // Quoted strings must not be coerced to bool/number/null.
    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":"true"})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= s);
    CPPUNIT_ASSERT_EQUAL(u"true"_ustr, s);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":"false"})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= s);
    CPPUNIT_ASSERT_EQUAL(u"false"_ustr, s);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":"42"})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= s);
    CPPUNIT_ASSERT_EQUAL(u"42"_ustr, s);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":"null"})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= s);
    CPPUNIT_ASSERT_EQUAL(u"null"_ustr, s);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":"\uD83D\uDE00"})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= s);
    CPPUNIT_ASSERT_EQUAL(OUString::fromUtf8("\xF0\x9F\x98\x80"), s);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":42})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= f);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(42.0, f, 1e-12);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":null})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= s);
    CPPUNIT_ASSERT(s.isEmpty());

    // Empty and zero-column results show an empty cell, like null.
    for (const char* pEmpty : { R"({"id":"1","status":"ok","result":[]})",
                                R"({"id":"1","status":"ok","result":[[]]})" })
    {
        s = u"x"_ustr;
        aRes = jsonResultToAny(pEmpty);
        CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
        CPPUNIT_ASSERT(aRes.aValue >>= s);
        CPPUNIT_ASSERT(s.isEmpty());
    }
    // Two empty rows [[],[]] should also produce an empty cell.
    const std::string aTwoEmptyRows = okReplyWith([](tools::JsonWriter& rWriter) {
        {
            auto aFirst = rWriter.startAnonArray();
        }
        auto aSecond = rWriter.startAnonArray();
    });
    s = u"x"_ustr;
    aRes = jsonResultToAny(aTwoEmptyRows);
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= s);
    CPPUNIT_ASSERT(s.isEmpty());

    // A flat list is a column; [[...]] is a row.
    const std::string aColumnJson = okReplyWith([](tools::JsonWriter& rWriter) {
        for (int n : { 1, 2, 3 })
            rWriter.putSimpleValue(n);
    });
    aRes = jsonResultToAny(aColumnJson);
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    // The flat list should produce a 3×1 grid.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMatrix;
    CPPUNIT_ASSERT(aRes.aValue >>= aMatrix);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aMatrix.getLength());
    for (sal_Int32 r = 0; r < 3; ++r)
    {
        CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aMatrix[r].getLength());
        CPPUNIT_ASSERT_DOUBLES_EQUAL(static_cast<double>(r + 1), gridNumber(aMatrix, r, 0), 1e-12);
    }

    const std::string aRowJson = okReplyWith([](tools::JsonWriter& rWriter) {
        auto aRow = rWriter.startAnonArray();
        for (int n : { 1, 2, 3 })
            rWriter.putSimpleValue(n);
    });
    aRes = jsonResultToAny(aRowJson);
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aRowMatrix;
    CPPUNIT_ASSERT(aRes.aValue >>= aRowMatrix);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aRowMatrix.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aRowMatrix[0].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.0, gridNumber(aRowMatrix, 0, 2), 1e-12);

    // Rectangular nested numeric lists should produce an R×C grid.
    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":[[1,2],[3,4]]})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
    CPPUNIT_ASSERT(aRes.aValue >>= aGrid);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aGrid.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aGrid[0].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aGrid[1].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, gridNumber(aGrid, 0, 0), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, gridNumber(aGrid, 0, 1), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.0, gridNumber(aGrid, 1, 0), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(4.0, gridNumber(aGrid, 1, 1), 1e-12);

    // Mixed grid keeps strings.
    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":[[1,"a"],[2,"b"]]})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMixed;
    CPPUNIT_ASSERT(aRes.aValue >>= aMixed);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aMixed.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aMixed[0].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aMixed[1].getLength());
    double f00 = 0;
    CPPUNIT_ASSERT(aMixed[0][0] >>= f00);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, f00, 1e-12);
    OUString s01;
    CPPUNIT_ASSERT(aMixed[0][1] >>= s01);
    CPPUNIT_ASSERT_EQUAL(u"a"_ustr, s01);
    double f10 = 0;
    CPPUNIT_ASSERT(aMixed[1][0] >>= f10);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, f10, 1e-12);
    OUString s11;
    CPPUNIT_ASSERT(aMixed[1][1] >>= s11);
    CPPUNIT_ASSERT_EQUAL(u"b"_ustr, s11);

    // Column vector: [[1],[2],[3]] → 3×1 (not a collapsed 1×3 row).
    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":[[1],[2],[3]]})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aCol;
    CPPUNIT_ASSERT(aRes.aValue >>= aCol);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aCol.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aCol[0].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aCol[1].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aCol[2].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, gridNumber(aCol, 0, 0), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, gridNumber(aCol, 1, 0), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.0, gridNumber(aCol, 2, 0), 1e-12);

    // Single-element list stays 1×1 matrix (not bare scalar) for stack consistency.
    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":[5]})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aOne;
    CPPUNIT_ASSERT(aRes.aValue >>= aOne);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOne.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOne[0].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(5.0, gridNumber(aOne, 0, 0), 1e-12);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":["one"]})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aOneString;
    CPPUNIT_ASSERT(aRes.aValue >>= aOneString);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOneString.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOneString[0].getLength());
    CPPUNIT_ASSERT(aOneString[0][0] >>= s);
    CPPUNIT_ASSERT_EQUAL(u"one"_ustr, s);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":[true]})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aOneBool;
    CPPUNIT_ASSERT(aRes.aValue >>= aOneBool);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOneBool.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOneBool[0].getLength());
    CPPUNIT_ASSERT(aOneBool[0][0] >>= b);
    CPPUNIT_ASSERT(b);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":[["a"],["b"]]})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aStringCol;
    CPPUNIT_ASSERT(aRes.aValue >>= aStringCol);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aStringCol.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aStringCol[0].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aStringCol[1].getLength());

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":[[1,2],["a","b"]]})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMixedRows;
    CPPUNIT_ASSERT(aRes.aValue >>= aMixedRows);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aMixedRows.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aMixedRows[0].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aMixedRows[1].getLength());

    aRes = jsonResultToAny(R"({"id":"1","status":"ok","result":[[1,2],[3]]})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));

    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError,
                         jsonResultToAny(R"({"id":"1","status":"ok","result":"\uD83D"})").eKind);
    CPPUNIT_ASSERT_EQUAL(
        ResultKind::ServiceError,
        jsonResultToAny(R"({"id":"1","status":"ok","result":1} trailing)").eKind);

    aRes = jsonResultToAny(R"({"id":"1","status":"ok"})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT(aRes.aValue >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
}

CPPUNIT_TEST_FIXTURE(Test, test_anyJsonFragment_roundTrip)
{
    // Check both result kind and cell value for each reply shape.
    using co::pythoncompute::jsonResultToAny;

    auto wrapOk = [](const OUString& sFragment) {
        tools::JsonWriter aWriter;
        aWriter.put("id", "t");
        aWriter.put("status", "ok");
        aWriter.putRaw("\"result\": " + std::string(sFragment.toUtf8()));
        return aWriter.finishAndGetAsStdString();
    };

    // Emit then parse should keep the shape: a row stays 1×N, a column N×1.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aRow{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(2.0),
                                           cpo::uno::Any(3.0) },
    };
    const OUString sRow = dataJson(cpo::uno::Any(aRow));
    ReplyResult aRes = jsonResultToAny(wrapOk(sRow));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aRowMat;
    CPPUNIT_ASSERT(aRes.aValue >>= aRowMat);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aRowMat.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aRowMat[0].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, gridNumber(aRowMat, 0, 1), 1e-12);

    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aColumn{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(2.0) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(3.0) },
    };
    const OUString sColumn = dataJson(cpo::uno::Any(aColumn));
    aRes = jsonResultToAny(wrapOk(sColumn));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aColumnMat;
    CPPUNIT_ASSERT(aRes.aValue >>= aColumnMat);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aColumnMat.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aColumnMat[2].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.0, gridNumber(aColumnMat, 2, 0), 1e-12);

    // Typed double 2×2 stays nested through emit → parse.
    cpo::uno::Sequence<cpo::uno::Sequence<double>> aDGrid{
        cpo::uno::Sequence<double>{ 1.0, 2.0 },
        cpo::uno::Sequence<double>{ 3.0, 4.0 },
    };
    const OUString sGrid = dataJson(cpo::uno::Any(aDGrid));
    aRes = jsonResultToAny(wrapOk(sGrid));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aParsedGrid;
    CPPUNIT_ASSERT(aRes.aValue >>= aParsedGrid);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aParsedGrid.getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(4.0, gridNumber(aParsedGrid, 1, 1), 1e-12);

    // Mixed grid keeps string cells.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMixed{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(u"a"_ustr) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(2.0), cpo::uno::Any(u"b"_ustr) },
    };
    const OUString sMixed = dataJson(cpo::uno::Any(aMixed));
    aRes = jsonResultToAny(wrapOk(sMixed));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMixedOut;
    CPPUNIT_ASSERT(aRes.aValue >>= aMixedOut);
    OUString s01;
    CPPUNIT_ASSERT(aMixedOut[0][1] >>= s01);
    CPPUNIT_ASSERT_EQUAL(u"a"_ustr, s01);

    // Quoted numeric string stays a string through the envelope.
    aRes = jsonResultToAny(okReply(u"t"_ustr, u"42"_ustr));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    OUString sQuoted;
    CPPUNIT_ASSERT(aRes.aValue >>= sQuoted);
    CPPUNIT_ASSERT_EQUAL(u"42"_ustr, sQuoted);
}

// Reply values, id, and error classification

// Parsing a reply should extract both the request id and a mixed row of values in one pass.
CPPUNIT_TEST_FIXTURE(Test, test_replyResultValuesInOnePass)
{
    using co::pythoncompute::jsonResultToAny;

    const ReplyResult aRes = jsonResultToAny(
        R"({"id":"py-1","images":[],"result":[[1.5,"a\u00e9",true,null]],)"
        R"("status":"ok","stdout":""})");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"py-1"_ustr, aRes.sId);

    // Null in the mixed row should map to an empty string alongside the scalar values.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
    CPPUNIT_ASSERT(aRes.aValue >>= aGrid);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aGrid.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(4), aGrid[0].getLength());
    CPPUNIT_ASSERT_EQUAL(1.5, aGrid[0][0].get<double>());
    CPPUNIT_ASSERT_EQUAL(u"a\u00e9"_ustr, aGrid[0][1].get<OUString>());
    CPPUNIT_ASSERT(aGrid[0][2].get<bool>());
    CPPUNIT_ASSERT_EQUAL(OUString(), aGrid[0][3].get<OUString>());
}

// Only a non-empty, valid UTF-8 string "id" on the top-level reply object should be accepted.
CPPUNIT_TEST_FIXTURE(Test, test_replyIdIsTopLevelString)
{
    using co::pythoncompute::jsonResultToAny;

    CPPUNIT_ASSERT_EQUAL(u"py-1"_ustr,
                         jsonResultToAny(R"({"id":"py-1","status":"ok","result":1})").sId);

    // Whitespace around keys should be ignored and string escapes decoded.
    CPPUNIT_ASSERT_EQUAL(u"a\"b\u00e9"_ustr,
                         jsonResultToAny(R"({ "id" : "a\"b\u00e9" })").sId);

    // A pretty-printed reply should parse like a compact one.
    const ReplyResult aPretty
        = jsonResultToAny("{\n\t\"id\" : \"py-2\" ,\r\n \"result\" : 2\n}\n");
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aPretty.eKind);
    CPPUNIT_ASSERT_EQUAL(u"py-2"_ustr, aPretty.sId);

    // A nested "id" should be ignored in favor of the top-level one.
    CPPUNIT_ASSERT_EQUAL(u"outer"_ustr,
                         jsonResultToAny(R"({"x":{"id":"inner"},"id":"outer"})").sId);

    // Non-object bodies and missing, empty, non-string, or invalid UTF-8 ids should yield empty.
    for (const char* pJson : { R"({"x":{"id":"inner"}})", R"({"id":5})", R"({"id":""})",
                               R"({"id":null})", R"({"id":["py-1"]})", R"([{"id":"py-1"}])",
                               "[1,2]", "not json", "{\"id\":\"\xC0\x80\"}" })
    {
        CPPUNIT_ASSERT_MESSAGE(pJson, jsonResultToAny(pJson).sId.isEmpty());
    }
}

// Error replies should be classified by their transient flag alone.
CPPUNIT_TEST_FIXTURE(Test, test_jsonErrorReplyKind)
{
    using co::pythoncompute::jsonResultToAny;

    // A user-code error should be deterministic and show #VALUE!.
    ReplyResult aRes = jsonResultToAny(errorReply("1", "boom"));
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"boom"_ustr, aRes.sError);
    CPPUNIT_ASSERT(aRes.sTraceback.isEmpty());
    double fErr = 0.0;
    CPPUNIT_ASSERT(aRes.aValue >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));

    // An error reply's traceback, kept only when it is a string.
    aRes = jsonResultToAny(errorReply("1", "boom", false, "tb\nline"));
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"boom"_ustr, aRes.sError);
    CPPUNIT_ASSERT_EQUAL(u"tb\nline"_ustr, aRes.sTraceback);
    // A traceback that is an array.
    const std::string aArray = replyWith(u"1"_ustr, [](tools::JsonWriter& rWriter) {
        rWriter.put("status", "error");
        rWriter.put("error", "boom");
        auto aTraceback = rWriter.startArray("traceback");
        rWriter.putSimpleValue(u"tb"_ustr);
    });
    aRes = jsonResultToAny(aArray);
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    // The reply is not bad, so its reason is kept.
    CPPUNIT_ASSERT_EQUAL(u"boom"_ustr, aRes.sError);
    CPPUNIT_ASSERT(aRes.sTraceback.isEmpty());
    // A traceback that is an object, after one that is a string: the later member replaces the
    // earlier one, and the reply is not bad.
    const std::string aObject = replyWith(u"1"_ustr, [](tools::JsonWriter& rWriter) {
        rWriter.put("status", "error");
        rWriter.put("error", "boom");
        rWriter.put("traceback", "tb");
        auto aTraceback = rWriter.startNode("traceback");
        rWriter.put("frame", "f");
    });
    aRes = jsonResultToAny(aObject);
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"boom"_ustr, aRes.sError);
    CPPUNIT_ASSERT(aRes.sTraceback.isEmpty());
    // A success keeps no reason, and a parse failure, here "ok" without a result, no traceback.
    aRes = jsonResultToAny(okReply(u"1"_ustr, 1.0));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.sError.isEmpty());
    CPPUNIT_ASSERT(aRes.sTraceback.isEmpty());
    const std::string aNoResult = replyWith(u"1"_ustr, [](tools::JsonWriter& rWriter) {
        rWriter.put("status", "ok");
        rWriter.put("traceback", "tb");
    });
    aRes = jsonResultToAny(aNoResult);
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT(!aRes.sError.isEmpty());
    CPPUNIT_ASSERT(aRes.sTraceback.isEmpty());

    // A disabled reply marked transient should be retried like any transient error and show
    // #VALUE!.
    fErr = 0.0;
    aRes = jsonResultToAny(errorReply("1", "Python compute is disabled", true));
    CPPUNIT_ASSERT_EQUAL(ResultKind::TransientError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"Python compute is disabled"_ustr, aRes.sError);
    CPPUNIT_ASSERT(aRes.aValue >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));

    // Any other error marked transient should be retried and show #VALUE!.
    fErr = 0.0;
    aRes = jsonResultToAny(errorReply("1", "Request timeout", true));
    CPPUNIT_ASSERT_EQUAL(ResultKind::TransientError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"Request timeout"_ustr, aRes.sError);
    CPPUNIT_ASSERT(aRes.aValue >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
}

// Error cases: reply id recovery

// A reply that fails mid-parse should still return any id read before the error.
CPPUNIT_TEST_FIXTURE(Test, test_replyIdKeptWhenParseStops)
{
    using co::pythoncompute::jsonResultToAny;

    // Truncated body.
    ReplyResult aRes = jsonResultToAny("{\"id\":\"py-1\"");
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"py-1"_ustr, aRes.sId);

    // Nest the result past the parser's own depth limit, stopping the parse after an escaped id.
    std::string sDeep = R"({"id":"a\"b","result":)" + std::string(100000, '[');
    sDeep += std::string(100000, ']') + "}";
    aRes = jsonResultToAny(sDeep);
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"a\"b"_ustr, aRes.sId);
}

// An over-nested member before "id" should reject the reply while still extracting the id.
CPPUNIT_TEST_FIXTURE(Test, test_replyIdKeptAfterDeepMemberBeforeIt)
{
    using co::pythoncompute::jsonResultToAny;

    // Nest past our depth limit but within the parser's, which keeps reading up to "id".
    const std::string sJson = R"({"data":)" + std::string(100, '[') + std::string(100, ']')
                              + R"(,"id":"py-1","result":1})";
    const ReplyResult aRes = jsonResultToAny(sJson);
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"py-1"_ustr, aRes.sId);
}

// A reply with a wrong-typed member before "id" should still finish its pending cell as #VALUE!
// rather than leaving it #BUSY!.
CPPUNIT_TEST_FIXTURE(Test, test_completeFinishesWhenIdFollowsBadMember)
{
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), {}, u"result=sorted"_ustr, {}) >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    const OUString sId = takeEmittedId();

    // Send a reply whose wrong-typed "error" appears before "id".
    tools::JsonWriter aWriter;
    aWriter.put("error", 5);
    aWriter.put("id", sId);
    aWriter.put("result", 1);
    aWriter.put("status", "ok");
    const std::string sReply = aWriter.finishAndGetAsStdString();
    CPPUNIT_ASSERT_EQUAL(1, completeStr(sReply));
    double f = 0;
    CPPUNIT_ASSERT(xLis->last() >>= f);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(f));
}

// Error cases: malformed reply members

// A known reply member with the wrong type or null should reject the reply as #VALUE! even
// alongside a valid result.
CPPUNIT_TEST_FIXTURE(Test, test_replyMemberWrongType)
{
    using co::pythoncompute::jsonResultToAny;

    struct WrongMember
    {
        const char* pName;
        void (*pWrite)(tools::JsonWriter&);
    };
    static constexpr WrongMember aWrongMembers[] = {
        { "status: number", [](tools::JsonWriter& rW) { rW.put("status", 1); } },
        { "status: null", [](tools::JsonWriter& rW) { rW.putNull("status"); } },
        { "error: number", [](tools::JsonWriter& rW) { rW.put("error", 5); } },
        { "error: null", [](tools::JsonWriter& rW) { rW.putNull("error"); } },
        { "transient: string", [](tools::JsonWriter& rW) { rW.put("transient", "yes"); } },
        { "transient: null", [](tools::JsonWriter& rW) { rW.putNull("transient"); } },
        { "session_reset: string", [](tools::JsonWriter& rW) { rW.put("session_reset", "true"); } },
        { "session_reset: null", [](tools::JsonWriter& rW) { rW.putNull("session_reset"); } },
        { "images: string", [](tools::JsonWriter& rW) { rW.put("images", "a"); } },
        { "images: object", [](tools::JsonWriter& rW) { auto aObj = rW.startNode("images"); } },
        { "images: null", [](tools::JsonWriter& rW) { rW.putNull("images"); } },
    };
    for (const WrongMember& rRow : aWrongMembers)
    {
        tools::JsonWriter aWriter;
        aWriter.put("id", "1");
        aWriter.put("result", 1);
        rRow.pWrite(aWriter);
        const ReplyResult aRes = jsonResultToAny(aWriter.finishAndGetAsStdString());
        CPPUNIT_ASSERT_EQUAL_MESSAGE(rRow.pName, ResultKind::ServiceError, aRes.eKind);
        double fErr = 0;
        CPPUNIT_ASSERT(aRes.aValue >>= fErr);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
    }

    // The same members with their expected types should keep the result.
    tools::JsonWriter aGood;
    aGood.put("id", "1");
    aGood.put("result", 1.0);
    aGood.put("status", "ok");
    aGood.put("error", "");
    aGood.put("transient", false);
    aGood.put("session_reset", false);
    {
        auto aImages = aGood.startArray("images");
    }
    const ReplyResult aRes = jsonResultToAny(aGood.finishAndGetAsStdString());
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    double f = 0;
    CPPUNIT_ASSERT(aRes.aValue >>= f);
    CPPUNIT_ASSERT_EQUAL(1.0, f);
}

// A reply with "session_reset": true should report a session reset for both ok and error
// replies, while false or omitted should not.
CPPUNIT_TEST_FIXTURE(Test, test_replySessionReset)
{
    using co::pythoncompute::jsonResultToAny;
    // Build a reply for request "1" with status, result 1, and optional session_reset.
    const auto reply = [](const char* pStatus, std::optional<bool> oReset) {
        tools::JsonWriter aWriter;
        aWriter.put("id", "1");
        aWriter.put("status", pStatus);
        aWriter.put("result", 1.0);
        if (oReset.has_value())
            aWriter.put("session_reset", *oReset);
        return aWriter.finishAndGetAsStdString();
    };

    // "session_reset": true should report the reset while keeping the result.
    ReplyResult aRes = jsonResultToAny(reply("ok", true));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT(aRes.bSessionReset);
    double f = 0;
    CPPUNIT_ASSERT(aRes.aValue >>= f);
    CPPUNIT_ASSERT_EQUAL(1.0, f);

    // "session_reset": false and omitted session_reset should report no reset.
    for (const std::optional<bool>& oReset : { std::optional<bool>(false), std::optional<bool>() })
    {
        aRes = jsonResultToAny(reply("ok", oReset));
        CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
        CPPUNIT_ASSERT(!aRes.bSessionReset);
    }

    // User code errors should still report session_reset when present.
    aRes = jsonResultToAny(reply("error", true));
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT(aRes.bSessionReset);
}

// A malformed reply should not report session_reset even if "session_reset": true is present.
CPPUNIT_TEST_FIXTURE(Test, test_replySessionResetBadReply)
{
    using co::pythoncompute::jsonResultToAny;

    tools::JsonWriter aBad;
    aBad.put("id", "1");
    aBad.put("status", true);
    aBad.put("result", 1.0);
    aBad.put("session_reset", true);
    const ReplyResult aRes = jsonResultToAny(aBad.finishAndGetAsStdString());
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT(!aRes.bSessionReset);
}

// An error reply with empty or missing error text should fill in a fallback message and show
// #VALUE!.
CPPUNIT_TEST_FIXTURE(Test, test_replyEmptyErrorText)
{
    using co::pythoncompute::jsonResultToAny;

    for (const char* pJson :
         { R"({"id":"1","status":"error","error":""})", R"({"id":"1","status":"error"})" })
    {
        const ReplyResult aRes = jsonResultToAny(pJson);
        CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
        CPPUNIT_ASSERT(!aRes.sError.isEmpty());
        double fErr = 0;
        CPPUNIT_ASSERT(aRes.aValue >>= fErr);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
    }

    // Empty error text should still honor the transient flag.
    const ReplyResult aTransient = jsonResultToAny(errorReply("1", "", true));
    CPPUNIT_ASSERT_EQUAL(ResultKind::TransientError, aTransient.eKind);
    CPPUNIT_ASSERT(!aTransient.sError.isEmpty());
    double fTransient = 0;
    CPPUNIT_ASSERT(aTransient.aValue >>= fTransient);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fTransient));
}

// Error cases: invalid result shapes

// A JSON object anywhere inside the result should be rejected.
CPPUNIT_TEST_FIXTURE(Test, test_replyObjectInResult)
{
    using co::pythoncompute::jsonResultToAny;

    for (const char* pResult : { R"({"a":1})", R"([1,{"a":1}])", R"([[{}]])" })
    {
        const std::string sJson = std::string(R"({"id":"1","result":)") + pResult + "}";
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pResult, ResultKind::ServiceError,
                                     jsonResultToAny(sJson).eKind);
    }

    // Objects inside an unknown member should still be allowed.
    tools::JsonWriter aWriter;
    aWriter.put("id", "1");
    aWriter.put("result", 1);
    {
        auto aMeta = aWriter.startNode("meta");
        auto aA = aWriter.startNode("a");
        auto aB = aWriter.startArray("b");
        auto aObj = aWriter.startStruct();
    }
    const ReplyResult aRes = jsonResultToAny(aWriter.finishAndGetAsStdString());
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    double f = 0;
    CPPUNIT_ASSERT(aRes.aValue >>= f);
    CPPUNIT_ASSERT_EQUAL(1.0, f);
}

// A mixed list like [1, [2]] with a scalar followed by a row should be rejected.
CPPUNIT_TEST_FIXTURE(Test, test_jsonScalarThenListIsServiceError)
{
    using co::pythoncompute::jsonResultToAny;
    const std::string aJson = okReplyWith([](tools::JsonWriter& rWriter) {
        rWriter.putSimpleValue(1);
        auto aRow = rWriter.startAnonArray();
        rWriter.putSimpleValue(2);
    });
    // Confirm the input is valid JSON with two elements before testing shape rejection.
    std::stringstream aStream{ aJson };
    boost::property_tree::ptree aTree;
    boost::property_tree::read_json(aStream, aTree);
    CPPUNIT_ASSERT_EQUAL(size_t(2), aTree.get_child("result").size());
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aJson).eKind);
}

// A mixed list like [[1], 2] with a row followed by a scalar should be rejected.
CPPUNIT_TEST_FIXTURE(Test, test_jsonListThenScalarIsServiceError)
{
    using co::pythoncompute::jsonResultToAny;
    const std::string aJson = okReplyWith([](tools::JsonWriter& rWriter) {
        {
            auto aRow = rWriter.startAnonArray();
            rWriter.putSimpleValue(1);
        }
        rWriter.putSimpleValue(2);
    });
    std::stringstream aStream{ aJson };
    boost::property_tree::ptree aTree;
    boost::property_tree::read_json(aStream, aTree);
    CPPUNIT_ASSERT_EQUAL(size_t(2), aTree.get_child("result").size());
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aJson).eKind);
}

// A result nested deeper than a list of lists should be rejected.
CPPUNIT_TEST_FIXTURE(Test, test_jsonThreeLevelColumnIsServiceError)
{
    using co::pythoncompute::jsonResultToAny;
    const std::string aJson = okReplyWith([](tools::JsonWriter& rWriter) {
        auto aOuter = rWriter.startAnonArray();
        for (int n : { 1, 2 })
        {
            auto aRow = rWriter.startAnonArray();
            rWriter.putSimpleValue(n);
        }
    });
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aJson).eKind);

    // Shapes that flatten to a 1×1 matrix, a 3×1 column, or an empty cell should also fail.
    for (const char* pResult : { "[[[1]]]", "[[1],[2],[[3]]]", "[[[]]]" })
    {
        const std::string sJson
            = std::string(R"({"id":"1","status":"ok","result":)") + pResult + "}";
        const ReplyResult aRes = jsonResultToAny(sJson);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pResult, ResultKind::ServiceError, aRes.eKind);
        double fErr = 0;
        CPPUNIT_ASSERT(aRes.aValue >>= fErr);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
    }
}

// A ragged list mixing empty and non-empty rows should be rejected in either order.
CPPUNIT_TEST_FIXTURE(Test, test_jsonEmptyRowBesideRowIsServiceError)
{
    using co::pythoncompute::jsonResultToAny;
    // Non-empty row followed by an empty row: [[1, 2], []].
    const std::string aRowThenEmpty = okReplyWith([](tools::JsonWriter& rWriter) {
        {
            auto aRow = rWriter.startAnonArray();
            rWriter.putSimpleValue(1);
            rWriter.putSimpleValue(2);
        }
        auto aEmpty = rWriter.startAnonArray();
    });
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aRowThenEmpty).eKind);

    // Empty row followed by a non-empty row: [[], [1]].
    const std::string aEmptyThenRow = okReplyWith([](tools::JsonWriter& rWriter) {
        {
            auto aEmpty = rWriter.startAnonArray();
        }
        auto aRow = rWriter.startAnonArray();
        rWriter.putSimpleValue(1);
    });
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aEmptyThenRow).eKind);
}

// Call getPy() and return the resulting volatile.
uno::Reference<sheet::XVolatileResult>
callPy(const cpo::uno::Reference<org::collaboraoffice::sheet::addin::XPythonComputeFunctions>& xPy,
       const OUString& sCode, const cpo::uno::Sequence<cpo::uno::Any>& aData = {},
       const uno::Reference<beans::XPropertySet>& xCaller = {},
       const table::CellAddress& rCell = cellA1())
{
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(xPy->getPy(rCell, xCaller, sCode, aData) >>= xVol);
    CPPUNIT_ASSERT(xVol.is());
    return xVol;
}

// Evaluate cell A(nRow + 1): call getPy(), claim the result, and call again if claim asks.
uno::Reference<sheet::XVolatileResult>
evalPy(const cpo::uno::Reference<org::collaboraoffice::sheet::addin::XPythonComputeFunctions>& xPy,
       sal_Int32 nRow, const OUString& sCode, const cpo::uno::Sequence<cpo::uno::Any>& aData = {},
       const uno::Reference<beans::XPropertySet>& xCaller = {})
{
    const table::CellAddress aCell(0, 0, nRow);
    const uno::Reference<sheet::XVolatileResult> xVol = callPy(xPy, sCode, aData, xCaller, aCell);
    const uno::Reference<org::collaboraoffice::sheet::XVolatileResultClaim> xPyRes(
        xVol, uno::UNO_QUERY_THROW);
    if (xPyRes->claim(aCell))
        return callPy(xPy, sCode, aData, xCaller, aCell);
    return xVol;
}

/** Decodes a JSON string value by parsing it inside a JsonWriter array. */
std::string parseJsonString(std::string_view rJson)
{
    tools::JsonWriter aWrap;
    {
        auto aArr = aWrap.startArray("v");
        aWrap.putRaw(rJson);
    }
    std::stringstream aStream(aWrap.finishAndGetAsStdString());
    boost::property_tree::ptree aTree;
    boost::property_tree::read_json(aStream, aTree);
    const boost::property_tree::ptree& rArr = aTree.get_child("v");
    CPPUNIT_ASSERT_EQUAL(size_t(1), rArr.size());
    return rArr.front().second.get_value<std::string>();
}

/** Asserts that findUnpairedSurrogate reports {sArgument, nUnit} for (rCode, PythonInitScript,
 *  rData) and that getPy(cellA1(), xDoc, rCode, rData) is refused: nothing is queued, and the
 *  volatile is a finished #VALUE! with a non-empty reason. Calling again gives the same volatile
 *  and still queues nothing. */
uno::Reference<sheet::XVolatileResult> assertRefused(
    const cpo::uno::Reference<org::collaboraoffice::sheet::addin::XPythonComputeFunctions>& xPy,
    std::u16string_view sArgument, sal_Unicode nUnit, const OUString& rCode,
    const cpo::uno::Sequence<cpo::uno::Any>& rData = {},
    const uno::Reference<beans::XPropertySet>& xDoc = {})
{
    OUString aInitScript;
    const uno::Reference<document::XDocumentPropertiesSupplier> xSupplier(xDoc, uno::UNO_QUERY);
    if (xSupplier.is())
    {
        const uno::Reference<document::XDocumentProperties> xProps
            = xSupplier->getDocumentProperties();
        if (xProps.is())
        {
            const uno::Reference<beans::XPropertySet> xUser(xProps->getUserDefinedProperties(),
                                                            uno::UNO_QUERY);
            if (xUser.is())
            {
                const uno::Reference<beans::XPropertySetInfo> xInfo = xUser->getPropertySetInfo();
                if (xInfo.is() && xInfo->hasPropertyByName(u"PythonInitScript"_ustr))
                    xUser->getPropertyValue(u"PythonInitScript"_ustr) >>= aInitScript;
            }
        }
    }
    const std::string aMsg
        = std::string(OUStringToOString(sArgument, RTL_TEXTENCODING_UTF8)) + " U+"
          + std::string(OString::number(nUnit, 16).toAsciiUpperCase());
    const std::optional<co::pythoncompute::UnpairedSurrogate> oFound
        = co::pythoncompute::findUnpairedSurrogate(rCode, aInitScript, rData);
    CPPUNIT_ASSERT_MESSAGE(aMsg, oFound.has_value());
    CPPUNIT_ASSERT_EQUAL_MESSAGE(aMsg, sArgument, oFound->argument);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(aMsg, nUnit, oFound->unit);

    const uno::Reference<sheet::XVolatileResult> xVol = callPy(xPy, rCode, rData, xDoc);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(aMsg, 0, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_MESSAGE(aMsg, takeLastEmit().id.isEmpty());
    rtl::Reference<CapturingResultListener> xListener(new CapturingResultListener);
    xVol->addResultListener(xListener);
    double fError = 0.0;
    CPPUNIT_ASSERT_MESSAGE(aMsg, xListener->last() >>= fError);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(aMsg, FormulaError::NoValue, GetDoubleErrorValue(fError));
    const org::collaboraoffice::sheet::VolatileResultDetail aDetail = detailOf(xVol);
    CPPUNIT_ASSERT_MESSAGE(aMsg, !aDetail.Reason.isEmpty());
    CPPUNIT_ASSERT_MESSAGE(aMsg, aDetail.Details.isEmpty());
    CPPUNIT_ASSERT_MESSAGE(aMsg, !isPendingNow(xVol));
    // The same arguments give the same object, and still no request.
    CPPUNIT_ASSERT_EQUAL_MESSAGE(aMsg, xVol.get(), callPy(xPy, rCode, rData, xDoc).get());
    CPPUNIT_ASSERT_EQUAL_MESSAGE(aMsg, 0, pythoncompute_queued_count_for_tests());
    return xVol;
}

/** Calls getPy(cellA1(), xDoc, rCode, rData), asserts that it queued one request, and returns
 *  it. */
TakenRequest assertSent(
    const cpo::uno::Reference<org::collaboraoffice::sheet::addin::XPythonComputeFunctions>& xPy,
    const OUString& rCode, const cpo::uno::Sequence<cpo::uno::Any>& rData = {},
    const uno::Reference<beans::XPropertySet>& xDoc = {})
{
    callPy(xPy, rCode, rData, xDoc);
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    return takeLastEmit();
}

// Volatile error detail

// The reason a reply gives for an error should stay on the volatile. A pending result and a
// success should carry none, and no result should carry output.
CPPUNIT_TEST_FIXTURE(Test, test_errorDetailOnVolatile)
{
    const uno::Reference<sheet::XVolatileResult> xErr = callPy(mxPy, u"result = 1/0"_ustr);
    CPPUNIT_ASSERT(detailOf(xErr).Reason.isEmpty());
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xErr->addResultListener(xLis);
    CPPUNIT_ASSERT_EQUAL(1, completeStr(errorReply(utf8(takeEmittedId()),
                                                   "ZeroDivisionError: division by zero")));
    double fErr = 0.0;
    CPPUNIT_ASSERT(xLis->last() >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
    CPPUNIT_ASSERT_EQUAL(u"ZeroDivisionError: division by zero"_ustr, detailOf(xErr).Reason);
    CPPUNIT_ASSERT(detailOf(xErr).Output.isEmpty());
    xErr->removeResultListener(xLis);
    // The same arguments give the same object, with the same reason.
    CPPUNIT_ASSERT_EQUAL(xErr.get(), callPy(mxPy, u"result = 1/0"_ustr).get());
    CPPUNIT_ASSERT_EQUAL(u"ZeroDivisionError: division by zero"_ustr, detailOf(xErr).Reason);

    const uno::Reference<sheet::XVolatileResult> xOk = callPy(mxPy, u"result = 1"_ustr);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 1));
    CPPUNIT_ASSERT(detailOf(xOk).Reason.isEmpty());

    // coolwsd's own reason for a transient failure, and the AddIn's for a reply it cannot use.
    const uno::Reference<sheet::XVolatileResult> xTransient = callPy(mxPy, u"result = 2"_ustr);
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(takeEmittedId(), u"Request timeout"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"Request timeout"_ustr, detailOf(xTransient).Reason);
    // An "ok" reply without a result.
    const uno::Reference<sheet::XVolatileResult> xMissing = callPy(mxPy, u"result = 3"_ustr);
    const std::string aMissing = replyWith(takeEmittedId(), [](tools::JsonWriter& rWriter) {
        rWriter.put("status", "ok");
    });
    CPPUNIT_ASSERT_EQUAL(1, completeStr(aMissing));
    CPPUNIT_ASSERT(!detailOf(xMissing).Reason.isEmpty());

    // The traceback of a failed reply is the details beside the reason; a success keeps none.
    const uno::Reference<sheet::XVolatileResult> xTrace = callPy(mxPy, u"result = 4"_ustr);
    CPPUNIT_ASSERT_EQUAL(1, completeStr(errorReply(utf8(takeEmittedId()), "ValueError: bad", false,
                                                   "Traceback\nValueError: bad")));
    CPPUNIT_ASSERT_EQUAL(u"ValueError: bad"_ustr, detailOf(xTrace).Reason);
    CPPUNIT_ASSERT_EQUAL(u"Traceback\nValueError: bad"_ustr, detailOf(xTrace).Details);
    const uno::Reference<sheet::XVolatileResult> xPrinted = callPy(mxPy, u"result = 6"_ustr);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 6));
    CPPUNIT_ASSERT(detailOf(xPrinted).Reason.isEmpty());
    CPPUNIT_ASSERT(detailOf(xPrinted).Details.isEmpty());
}

// The reason and traceback of a reply should each be cut to 8192 UTF-16 code units and an
// ellipsis, never inside a surrogate pair.
CPPUNIT_TEST_FIXTURE(Test, test_errorDetailCapped)
{
    // A reason and a traceback over the cap reach the volatile cut, 8192 units and the ellipsis.
    const std::string aLong(9000, 'x');
    const uno::Reference<sheet::XVolatileResult> xVol = callPy(mxPy, u"result = 7"_ustr);
    CPPUNIT_ASSERT_EQUAL(1, completeStr(errorReply(utf8(takeEmittedId()), aLong, false, aLong)));
    const OUString aCut(RepeatedUChar('x', 8192) + u"\u2026");
    CPPUNIT_ASSERT_EQUAL(aCut, detailOf(xVol).Reason);
    CPPUNIT_ASSERT_EQUAL(aCut, detailOf(xVol).Details);

    using co::pythoncompute::jsonResultToAny;
    // A reason and a traceback of exactly 8192 units are kept whole, with no ellipsis.
    const std::string aExact(8192, 'x');
    ReplyResult aRes = jsonResultToAny(errorReply("1", aExact, false, aExact));
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(OUString::fromUtf8(aExact), aRes.sError);
    CPPUNIT_ASSERT_EQUAL(OUString::fromUtf8(aExact), aRes.sTraceback);

    // U+1F600 at code units 8191 and 8192 is left out whole.
    const std::string aPair = std::string(8191, 'x') + "\xF0\x9F\x98\x80" + std::string(10, 'x');
    aRes = jsonResultToAny(errorReply("1", aPair, false, aPair));
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    const OUString aPairCut(RepeatedUChar('x', 8191) + u"\u2026");
    CPPUNIT_ASSERT_EQUAL(aPairCut, aRes.sError);
    CPPUNIT_ASSERT_EQUAL(aPairCut, aRes.sTraceback);
}

// Shared session and session reset

// In a shared session, a cell should accept its finished result once, then rerun in the
// same result object on its next recalculation and notify #BUSY! when drained.
CPPUNIT_TEST_FIXTURE(Test, test_sharedSessionRunsAgainOnRecalc)
{
    setKitSession("document");
    const uno::Reference<sheet::XVolatileResult> xFirst
        = evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared);
    const OUString sId = takeEmittedId();
    // While pending, repeated evaluations should reuse the same object and queue nothing.
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xFirst->addResultListener(xLis);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(sId, 1));
    // Listener sees initial value on attach plus the completed result (count 2).
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis->count());
    // First recalculation after completion should claim the result without queueing a rerun.
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis->count());
    // Non-claiming evaluations should reuse the finished result and queue nothing.
    for (int i = 0; i < 2; ++i)
        CPPUNIT_ASSERT_EQUAL(xFirst.get(), callPy(mxPy, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    // Next recalculation should trigger a rerun in the same object and defer #BUSY! until drain.
    const uno::Reference<org::collaboraoffice::sheet::XVolatileResultClaim> xPyRes(
        xFirst, uno::UNO_QUERY_THROW);
    CPPUNIT_ASSERT(!isPendingNow(xFirst));
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), callPy(mxPy, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT(xPyRes->claim(table::CellAddress(0, 0, 0)));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), callPy(mxPy, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT(isPendingNow(xFirst));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis->count());
    // Another evaluation while pending should change nothing.
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis->count());
    // Draining should emit the rerun with a new id and notify the listener with #BUSY!.
    const OUString sId2 = takeEmittedId();
    CPPUNIT_ASSERT(sId2 != sId);
    CPPUNIT_ASSERT_EQUAL(u"result=x"_ustr, OUString::fromUtf8(g_aTaken.back().code));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), xLis->count());
    CPPUNIT_ASSERT(isBusy(xLis->last()));
    // An empty drain should not notify again.
    takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), xLis->count());
    xFirst->removeResultListener(xLis);
}

// A user-code error in a shared session should also rerun on the cell's next recalculation.
CPPUNIT_TEST_FIXTURE(Test, test_sharedSessionRerunOfError)
{
    setKitSession("document");
    const uno::Reference<sheet::XVolatileResult> xFirst
        = evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared);
    const OUString sId = takeEmittedId();
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xFirst->addResultListener(xLis);

    CPPUNIT_ASSERT_EQUAL(1, completeStr(errorReply(utf8(sId), "NameError", false, "tb")));
    // Listener sees initial value on attach plus the error (count 2).
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis->count());
    CPPUNIT_ASSERT_EQUAL(u"NameError"_ustr, detailOf(xFirst).Reason);
    CPPUNIT_ASSERT_EQUAL(u"tb"_ustr, detailOf(xFirst).Details);

    // First evaluation claims the error. The next recalculation should queue one rerun.
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT(detailOf(xFirst).Reason.isEmpty());
    CPPUNIT_ASSERT(detailOf(xFirst).Details.isEmpty());
    // Draining should notify the listener with #BUSY!.
    takeEmittedId();
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), xLis->count());
    CPPUNIT_ASSERT(isBusy(xLis->last()));
    xFirst->removeResultListener(xLis);
}

// A shared-session rerun exceeding the payload cap should finish as an error without
// sending a request and notify the listener once at the next drain. Its reason should be given
// from then on, with the error it belongs to, not with the value the listener still holds.
CPPUNIT_TEST_FIXTURE(Test, test_sharedSessionRerunOverCapFinishesAtDrain)
{
    setKitSession("document");
    const uno::Reference<sheet::XVolatileResult> xFirst
        = evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared);
    const OUString sId = takeEmittedId();
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xFirst->addResultListener(xLis);

    // Complete the first run and claim it.
    CPPUNIT_ASSERT_EQUAL(1, completeOk(sId, 1));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis->count());
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());

    // Cap below the 8-byte code length. Installing the wakeup should not fire yet.
    pythoncompute_set_max_payload_bytes(7);
    g_nWakeups = 0;
    pythoncompute_set_wakeup(testWakeup);
    CPPUNIT_ASSERT_EQUAL(0, g_nWakeups);

    // Next recalculation should fail locally without queueing a request.
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT(!isPendingNow(xFirst));
    CPPUNIT_ASSERT(detailOf(xFirst).Reason.isEmpty());
    CPPUNIT_ASSERT(detailOf(xFirst).Details.isEmpty());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis->count());
    // Wakeup should fire once even with an empty outbox.
    CPPUNIT_ASSERT_EQUAL(1, g_nWakeups);
    // Draining should emit nothing and deliver the error to the listener once.
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), xLis->count());
    CPPUNIT_ASSERT(!xLis->last().has<OUString>());
    CPPUNIT_ASSERT(!isBusy(xLis->last()));
    CPPUNIT_ASSERT(!detailOf(xFirst).Reason.isEmpty());
    takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), xLis->count());
    xFirst->removeResultListener(xLis);
}

// Hard recalculation on a claimed shared cell should rerun once in the same object,
// and the arrival recalculation should claim the new result without another rerun.
CPPUNIT_TEST_FIXTURE(Test, test_sharedSessionHardRecalcRunsOnce)
{
    setKitSession("document");
    const uno::Reference<sheet::XVolatileResult> xVol
        = evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 1));
    CPPUNIT_ASSERT_EQUAL(xVol.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    // Hard recalculate and verify one rerun in the same object.
    const uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHard(
        xVol, uno::UNO_QUERY_THROW);
    xHard->invalidateForHardRecalc(-1);
    CPPUNIT_ASSERT_EQUAL(xVol.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 2));
    // Arrival recalculation should accept the new result without queueing again.
    CPPUNIT_ASSERT_EQUAL(xVol.get(), evalPy(mxPy, 0, u"result=x"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
}

// Two cells with identical code and data in a shared session should have separate results,
// and recalculating one cell should rerun only that cell.
CPPUNIT_TEST_FIXTURE(Test, test_sharedSessionTwinCellsRunOnce)
{
    setKitSession("document");
    const table::CellAddress aA3(0, 0, 2);
    const uno::Reference<sheet::XVolatileResult> xVol3
        = evalPy(mxPy, 2, u"result=5"_ustr, {}, mxShared);
    const uno::Reference<sheet::XVolatileResult> xVol4
        = evalPy(mxPy, 3, u"result=5"_ustr, {}, mxShared);
    CPPUNIT_ASSERT(xVol3.get() != xVol4.get());
    takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(size_t(2), g_aTaken.size());
    for (const TakenRequest& rTaken : g_aTaken)
        CPPUNIT_ASSERT_EQUAL(1, completeOk(rTaken.id, 5));

    // Both cells claim their results in any order without rerunning.
    CPPUNIT_ASSERT_EQUAL(xVol4.get(), evalPy(mxPy, 3, u"result=5"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(xVol3.get(), evalPy(mxPy, 2, u"result=5"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    // A claim without a preceding call should do nothing.
    const uno::Reference<org::collaboraoffice::sheet::XVolatileResultClaim> xPyRes(
        xVol3, uno::UNO_QUERY_THROW);
    CPPUNIT_ASSERT(!xPyRes->claim(aA3));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    // The same row on another sheet should get its own result object.
    const uno::Reference<sheet::XVolatileResult> xOther
        = callPy(mxPy, u"result=5"_ustr, {}, mxShared, table::CellAddress(1, 0, 2));
    CPPUNIT_ASSERT(xOther.get() != xVol3.get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 5));

    // Recalculating A3 should rerun only A3, then settle on the new result.
    CPPUNIT_ASSERT_EQUAL(xVol3.get(), evalPy(mxPy, 2, u"result=5"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 5));
    CPPUNIT_ASSERT_EQUAL(xVol3.get(), evalPy(mxPy, 2, u"result=5"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    // Recalculating A4 next should rerun A4.
    CPPUNIT_ASSERT_EQUAL(xVol4.get(), evalPy(mxPy, 3, u"result=5"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
}

// Resetting the shared session should rerun even an unclaimed finished result in the same
// object and notify its listener on drain.
CPPUNIT_TEST_FIXTURE(Test, test_sessionResetRerunsUnclaimedSharedResult)
{
    setKitSession("document");
    const uno::Reference<sheet::XVolatileResult> xVol
        = callPy(mxPy, u"result=reset"_ustr, {}, mxShared);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 7));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    const sal_Int32 nNotified = xLis->count();

    // Without a reset, a non-claiming call reuses the finished result.
    CPPUNIT_ASSERT_EQUAL(xVol.get(), callPy(mxPy, u"result=reset"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    // After a reset, the next call should queue a rerun in the same object.
    pythoncompute_session_reset();
    CPPUNIT_ASSERT_EQUAL(xVol.get(), callPy(mxPy, u"result=reset"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT(isPendingNow(xVol));
    CPPUNIT_ASSERT_EQUAL(u"result=reset"_ustr, OUString::fromUtf8(takeLastEmit().code));
    // Draining should notify the existing listener with #BUSY!.
    CPPUNIT_ASSERT_EQUAL(nNotified + 1, xLis->count());
    CPPUNIT_ASSERT(isBusy(xLis->last()));
    xVol->removeResultListener(xLis);
}

// A reply carrying session_reset should trigger one recalculation and ignore repeat
// session_reset replies inside the retry window.
CPPUNIT_TEST_FIXTURE(Test, test_sessionResetResponseTriggersOneRun)
{
    setKitSession("document");
    const uno::Reference<sheet::XVolatileResult> xVol
        = callPy(mxPy, u"result=reset"_ustr, {}, mxShared);
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_take_session_reset());
    CPPUNIT_ASSERT_EQUAL(1, completeOkSessionReset(takeEmittedId(), 9));
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_take_session_reset());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_take_session_reset()); // flag is consumed

    // A repeat session_reset during the retry window should be ignored.
    pythoncompute_session_reset();
    CPPUNIT_ASSERT_EQUAL(xVol.get(), callPy(mxPy, u"result=reset"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, completeOkSessionReset(takeEmittedId(), 9));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_take_session_reset());

    // Once the retry window expires, a later session_reset should be accepted again.
    pythoncompute_set_retry_ms_for_tests(0);
    callPy(mxPy, u"result=reset2"_ustr, {}, mxShared);
    CPPUNIT_ASSERT_EQUAL(1, completeOkSessionReset(takeEmittedId(), 1));
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_take_session_reset());
}

// After an accepted session_reset, further session_reset replies should be ignored while
// any request stays pending, and isolated replies should never trigger a reset.
CPPUNIT_TEST_FIXTURE(Test, test_sessionResetIgnoredUntilRequestsIdle)
{
    pythoncompute_set_retry_ms_for_tests(0);

    // Isolated replies should never trigger a session reset.
    callPy(mxPy, u"result=iso"_ustr);
    CPPUNIT_ASSERT_EQUAL(1, completeOkSessionReset(takeEmittedId(), 1));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_take_session_reset());

    setKitSession("document");
    const uno::Reference<sheet::XVolatileResult> xFirst
        = callPy(mxPy, u"result=first"_ustr, {}, mxShared);
    const OUString sFirst = takeEmittedId();
    const uno::Reference<sheet::XVolatileResult> xSecond
        = callPy(mxPy, u"result=second"_ustr, {}, mxShared);
    const OUString sSecond = takeEmittedId();
    CPPUNIT_ASSERT_EQUAL(1, completeOkSessionReset(sFirst, 1));
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_take_session_reset());

    // Queue a rerun while the second request is still pending to keep requests non-idle.
    pythoncompute_session_reset();
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), callPy(mxPy, u"result=first"_ustr, {}, mxShared).get());
    const OUString sRerun = takeEmittedId();
    CPPUNIT_ASSERT_EQUAL(1, completeOkSessionReset(sSecond, 2));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_take_session_reset());
    CPPUNIT_ASSERT_EQUAL(1, completeOkSessionReset(sRerun, 1));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_take_session_reset());

    // Once idle past the 0 ms window, the next session_reset should be accepted.
    CPPUNIT_ASSERT_EQUAL(xSecond.get(), callPy(mxPy, u"result=second"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, completeOkSessionReset(takeEmittedId(), 2));
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_take_session_reset());
}

// A shared request still pending during a session reset should rerun once more after it
// finishes, reusing the same result object.
CPPUNIT_TEST_FIXTURE(Test, test_sessionResetRerunsPendingSharedRequest)
{
    setKitSession("document");
    const uno::Reference<sheet::XVolatileResult> xFirst
        = callPy(mxPy, u"result=first"_ustr, {}, mxShared);
    const OUString sFirst = takeEmittedId();
    const uno::Reference<sheet::XVolatileResult> xSecond
        = callPy(mxPy, u"result=second"_ustr, {}, mxShared);
    const OUString sSecond = takeEmittedId();

    // First reply triggers a session reset while the second request is still pending.
    CPPUNIT_ASSERT_EQUAL(1, completeOkSessionReset(sFirst, 1));
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_take_session_reset());
    pythoncompute_session_reset();

    // Still pending: same object and nothing queued yet.
    CPPUNIT_ASSERT_EQUAL(xSecond.get(), callPy(mxPy, u"result=second"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    // Completing the pending request (even with an error) should cause one rerun.
    CPPUNIT_ASSERT_EQUAL(
        1, completeStr(errorReply(OUStringToOString(sSecond, RTL_TEXTENCODING_UTF8), "NameError")));
    CPPUNIT_ASSERT_EQUAL(xSecond.get(), callPy(mxPy, u"result=second"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(xSecond.get(), callPy(mxPy, u"result=second"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    const TakenRequest aRerun = takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(u"result=second"_ustr, OUString::fromUtf8(aRerun.code));
    // The rerun's result should stick without another rerun.
    CPPUNIT_ASSERT_EQUAL(1, completeOk(aRerun.id, 2));
    CPPUNIT_ASSERT_EQUAL(xSecond.get(), callPy(mxPy, u"result=second"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    // The first cell, already finished at reset time, should also rerun.
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), callPy(mxPy, u"result=first"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
}

// Transient errors inside their retry window and #BLOCKED! results should not be rerun
// by claims or by session reset.
CPPUNIT_TEST_FIXTURE(Test, test_sharedSessionKeepsLocalAndTransientResults)
{
    setKitSession("document");
    const uno::Reference<sheet::XVolatileResult> xTransient
        = evalPy(mxPy, 1, u"result=t"_ustr, {}, mxShared);
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(takeEmittedId(), u"x"_ustr));
    for (int i = 0; i < 3; ++i)
        CPPUNIT_ASSERT_EQUAL(xTransient.get(),
                             evalPy(mxPy, 1, u"result=t"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    setKitBrokers(false);
    const uno::Reference<sheet::XVolatileResult> xDisabled
        = evalPy(mxPy, 2, u"result=d"_ustr, {}, mxShared);
    for (int i = 0; i < 3; ++i)
        CPPUNIT_ASSERT_EQUAL(xDisabled.get(),
                             evalPy(mxPy, 2, u"result=d"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    pythoncompute_session_reset();
    CPPUNIT_ASSERT_EQUAL(xDisabled.get(),
                         evalPy(mxPy, 2, u"result=d"_ustr, {}, mxShared).get());
    setKitBrokers(true);
    CPPUNIT_ASSERT_EQUAL(xTransient.get(),
                         evalPy(mxPy, 1, u"result=t"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
}

// In document session mode, only a document with boolean PythonSharedSession = true
// should run in the shared session and rerun on recalculation.
CPPUNIT_TEST_FIXTURE(Test, test_documentAsksSharedSession)
{
    setKitSession("document");
    const rtl::Reference<FakeDocument> xPlain(new FakeDocument);
    const rtl::Reference<FakeDocument> xShared(new FakeDocument);
    xShared->setUserProperty(u"PythonSharedSession"_ustr, cpo::uno::Any(true));
    const rtl::Reference<FakeDocument> xOff(new FakeDocument);
    xOff->setUserProperty(u"PythonSharedSession"_ustr, cpo::uno::Any(false));
    const rtl::Reference<FakeDocument> xText(new FakeDocument);
    xText->setUserProperty(u"PythonSharedSession"_ustr, cpo::uno::Any(u"true"_ustr));

    // Missing document, missing property, false, and string "true" should all stay isolated.
    uno::Reference<sheet::XVolatileResult> xPlainVol; // keep alive like a Calc listener
    for (const rtl::Reference<FakeDocument>& xDoc :
         { rtl::Reference<FakeDocument>(), xPlain, xOff, xText })
    {
        const uno::Reference<sheet::XVolatileResult> xVol
            = evalPy(mxPy, 0, u"result=plain"_ustr, {}, xDoc);
        if (!xPlainVol.is())
        {
            xPlainVol = xVol;
            const TakenRequest aTaken = takeLastEmit();
            CPPUNIT_ASSERT(!requestShared(aTaken));
            CPPUNIT_ASSERT_EQUAL(1, completeOk(aTaken.id, 1));
        }
        CPPUNIT_ASSERT_EQUAL(xPlainVol.get(), xVol.get());
        for (int i = 0; i < 2; ++i)
            CPPUNIT_ASSERT_EQUAL(xVol.get(), evalPy(mxPy, 0, u"result=plain"_ustr, {}, xDoc).get());
        CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    }

    // Boolean true should produce a distinct shared result that reruns on recalculation.
    const uno::Reference<sheet::XVolatileResult> xFirst
        = evalPy(mxPy, 0, u"result=plain"_ustr, {}, xShared);
    CPPUNIT_ASSERT(xFirst.get() != xPlainVol.get());
    const TakenRequest aTaken = takeLastEmit();
    CPPUNIT_ASSERT(requestShared(aTaken));
    CPPUNIT_ASSERT_EQUAL(1, completeOk(aTaken.id, 1));
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), evalPy(mxPy, 0, u"result=plain"_ustr, {}, xShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(xFirst.get(), evalPy(mxPy, 0, u"result=plain"_ustr, {}, xShared).get());
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT(requestShared(takeLastEmit()));
}

// Only "document" session mode should honor PythonSharedSession. "isolated" and unknown
// values should always run isolated.
CPPUNIT_TEST_FIXTURE(Test, test_sessionConfigOverridesDocument)
{
    // "isolated" should ignore the document property.
    setKitSession("isolated");
    const uno::Reference<sheet::XVolatileResult> xVol
        = evalPy(mxPy, 0, u"result=iso"_ustr, {}, mxShared);
    const TakenRequest aTaken = takeLastEmit();
    CPPUNIT_ASSERT(!requestShared(aTaken));
    CPPUNIT_ASSERT_EQUAL(1, completeOk(aTaken.id, 1));
    for (int i = 0; i < 2; ++i)
        CPPUNIT_ASSERT_EQUAL(xVol.get(), evalPy(mxPy, 0, u"result=iso"_ustr, {}, mxShared).get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    // "document" should honor the property and keep documents without it isolated.
    const rtl::Reference<FakeDocument> xPlain(new FakeDocument);
    setKitSession("document");
    callPy(mxPy, u"result=doc"_ustr, {}, mxShared);
    CPPUNIT_ASSERT(requestShared(takeLastEmit()));
    callPy(mxPy, u"result=doc"_ustr, {}, xPlain);
    CPPUNIT_ASSERT(!requestShared(takeLastEmit()));

    // Any unrecognized session value should fall back to isolated.
    for (const char* pWord : { "shared", "Shared", "Document" })
    {
        setKitSession(pWord);
        callPy(mxPy, "result='" + OUString::createFromAscii(pWord) + "'", {}, mxShared);
        CPPUNIT_ASSERT(!requestShared(takeLastEmit()));
    }
}

// Init script

CPPUNIT_TEST_FIXTURE(Test, test_documentInitScript)
{
    // The document's PythonInitScript property, when it is a string that is not empty, goes in
    // the request, in every session mode, and so is part of the key.
    const rtl::Reference<FakeDocument> xPlain(new FakeDocument);
    const rtl::Reference<FakeDocument> xScript(new FakeDocument);
    xScript->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(u"import math"_ustr));
    const rtl::Reference<FakeDocument> xOther(new FakeDocument);
    xOther->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(u"import os"_ustr));
    const rtl::Reference<FakeDocument> xEmpty(new FakeDocument);
    xEmpty->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(OUString()));
    const rtl::Reference<FakeDocument> xBool(new FakeDocument);
    xBool->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(true));

    for (int nSession : { 0, 1 })
    {
        pythoncompute_reset_for_tests();
        setKitSession(nSession ? "document" : "isolated");

        // No script: no document, no property, an empty string, or not a string. All are one
        // key, the key of a call without a document.
        uno::Reference<sheet::XVolatileResult> xPlainVol; // held, as Calc's listener holds it
        for (const rtl::Reference<FakeDocument>& xDoc :
             { rtl::Reference<FakeDocument>(), xPlain, xEmpty, xBool })
        {
            const uno::Reference<sheet::XVolatileResult> xVol
                = callPy(mxPy, u"result=init"_ustr, {}, xDoc);
            if (!xPlainVol.is())
            {
                xPlainVol = xVol;
                const TakenRequest aTaken = takeLastEmit();
                CPPUNIT_ASSERT(!aTaken.id.isEmpty());
                CPPUNIT_ASSERT(!aTaken.initScript);
                CPPUNIT_ASSERT_EQUAL(1, completeOk(aTaken.id, 1.0));
            }
            CPPUNIT_ASSERT_EQUAL(xPlainVol.get(), xVol.get());
            CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
        }

        // A script: a new key, and the request carries it.
        const uno::Reference<sheet::XVolatileResult> xScriptVol
            = callPy(mxPy, u"result=init"_ustr, {}, xScript);
        CPPUNIT_ASSERT(xScriptVol.get() != xPlainVol.get());
        CPPUNIT_ASSERT_EQUAL(std::string("import math"),
                             takeLastEmit().initScript.value_or("(none)"));
        CPPUNIT_ASSERT_EQUAL(xScriptVol.get(),
                             callPy(mxPy, u"result=init"_ustr, {}, xScript).get());
        CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

        // Another script: another key.
        const uno::Reference<sheet::XVolatileResult> xOtherVol
            = callPy(mxPy, u"result=init"_ustr, {}, xOther);
        CPPUNIT_ASSERT(xOtherVol.get() != xScriptVol.get());
        CPPUNIT_ASSERT(xOtherVol.get() != xPlainVol.get());
        CPPUNIT_ASSERT_EQUAL(std::string("import os"),
                             takeLastEmit().initScript.value_or("(none)"));
    }

    // A hard-recalc rerun of a cell with a script sends the script again.
    const uno::Reference<sheet::XVolatileResult> xRerunVol
        = callPy(mxPy, u"result=rerun"_ustr, {}, xScript);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 1.0));
    const uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHard(
        xRerunVol, uno::UNO_QUERY_THROW);
    xHard->invalidateForHardRecalc(-1);
    CPPUNIT_ASSERT_EQUAL(xRerunVol.get(),
                         callPy(mxPy, u"result=rerun"_ustr, {}, xScript).get());
    const TakenRequest aRerun = takeLastEmit();
    CPPUNIT_ASSERT(!aRerun.id.isEmpty());
    CPPUNIT_ASSERT_EQUAL(std::string("import math"), aRerun.initScript.value_or("(none)"));
}

CPPUNIT_TEST_FIXTURE(Test, test_documentInitScriptBytes)
{
    // The script is raw UTF-8 beside the code, the data JSON and the shared flag, none of which
    // it changes.
    const rtl::Reference<FakeDocument> xDoc(new FakeDocument);
    xDoc->setUserProperty(u"PythonInitScript"_ustr,
                          cpo::uno::Any(u"import math\nk = \"\u00e9\""_ustr));
    xDoc->setUserProperty(u"PythonSharedSession"_ustr, cpo::uno::Any(true));
    setKitSession("document");
    callPy(mxPy, u"result=data"_ustr, { cpo::uno::Any(7.0) }, xDoc);
    const TakenRequest aTaken = takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(std::string("import math\nk = \"\xC3\xA9\""),
                         aTaken.initScript.value_or("(none)"));
    CPPUNIT_ASSERT_EQUAL(std::string("result=data"), aTaken.code);
    CPPUNIT_ASSERT_EQUAL(std::string("7"), aTaken.data);
    CPPUNIT_ASSERT(requestShared(aTaken));
}

CPPUNIT_TEST_FIXTURE(Test, test_documentInitScriptCountsInPayload)
{
    // max_payload_bytes counts the init script with the code and the data: 20 + 11 + 1 bytes fit
    // at 32, not at 31.
    const rtl::Reference<FakeDocument> xDoc(new FakeDocument);
    xDoc->setUserProperty(u"PythonInitScript"_ustr,
                          cpo::uno::Any(u"import math\nk = \"\u00e9\""_ustr));
    // The refused request is a transient error, cached until the retry time passes.
    pythoncompute_set_retry_ms_for_tests(0);

    // One byte under the total, nothing is queued.
    pythoncompute_set_max_payload_bytes(31);
    callPy(mxPy, u"result=data"_ustr, { cpo::uno::Any(7.0) }, xDoc);
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    // At the total, the request is queued.
    pythoncompute_set_max_payload_bytes(32);
    callPy(mxPy, u"result=data"_ustr, { cpo::uno::Any(7.0) }, xDoc);
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
}

CPPUNIT_TEST_FIXTURE(Test, test_documentInitScriptCacheKey)
{
    // A NUL in the code cannot stand in for the shared flag: code "a\0" with no data, isolated,
    // and code "a" with no data, shared, are two keys and two requests.
    setKitSession("document");
    const rtl::Reference<FakeDocument> xIsolated(new FakeDocument);
    xIsolated->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(u"import math"_ustr));
    const rtl::Reference<FakeDocument> xShared(new FakeDocument);
    xShared->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(u"import math"_ustr));
    xShared->setUserProperty(u"PythonSharedSession"_ustr, cpo::uno::Any(true));
    const uno::Reference<sheet::XVolatileResult> xCodeNul
        = callPy(mxPy, u"a\0"_ustr, {}, xIsolated);
    CPPUNIT_ASSERT(!requestShared(takeLastEmit()));
    const uno::Reference<sheet::XVolatileResult> xSharedPlain
        = callPy(mxPy, u"a"_ustr, {}, xShared);
    CPPUNIT_ASSERT(xSharedPlain.get() != xCodeNul.get());
    CPPUNIT_ASSERT(requestShared(takeLastEmit()));

    // Passes with a key that puts the script's length in front of it; guards against hashing
    // the script and the code as one run of bytes.
    const rtl::Reference<FakeDocument> xAb(new FakeDocument);
    xAb->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(u"ab"_ustr));
    const rtl::Reference<FakeDocument> xA(new FakeDocument);
    xA->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(u"a"_ustr));
    const uno::Reference<sheet::XVolatileResult> xAbC = callPy(mxPy, u"c"_ustr, {}, xAb);
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
    CPPUNIT_ASSERT(callPy(mxPy, u"bc"_ustr, {}, xA).get() != xAbC.get());
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
}

// Error cases: init script limits

CPPUNIT_TEST_FIXTURE(Test, test_documentInitScriptOverCap)
{
    // PythonInitScript is capped at 65536 UTF-8 bytes. Over it, nothing is queued and the cell
    // finishes with #VALUE! and a non-empty reason. Exactly at the cap still runs; the cap is
    // independent of max_payload_bytes.
    const rtl::Reference<FakeDocument> xOver(new FakeDocument);
    xOver->setUserProperty(u"PythonInitScript"_ustr,
                           cpo::uno::Any(OUString::createFromAscii(std::string(65537, 'a'))));
    const uno::Reference<sheet::XVolatileResult> xOverVol
        = callPy(mxPy, u"result=over"_ustr, {}, xOver);
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    rtl::Reference<CapturingResultListener> xListener(new CapturingResultListener);
    xOverVol->addResultListener(xListener);
    double fError = 0.0;
    CPPUNIT_ASSERT(xListener->last() >>= fError);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fError));
    CPPUNIT_ASSERT(!detailOf(xOverVol).Reason.isEmpty());
    CPPUNIT_ASSERT(!isPendingNow(xOverVol));

    // Sheet-0 hard recalc reuses the volatile and defers its #VALUE! notification without
    // queueing a request.
    const uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHardOver(
        xOverVol, uno::UNO_QUERY_THROW);
    xHardOver->invalidateForHardRecalc(0);
    CPPUNIT_ASSERT_EQUAL(xOverVol.get(), callPy(mxPy, u"result=over"_ustr, {}, xOver).get());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xListener->count());
    Scheduler::ProcessEventsToIdle();
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xListener->count());
    fError = 0.0;
    CPPUNIT_ASSERT(xListener->last() >>= fError);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fError));
    CPPUNIT_ASSERT(!detailOf(xOverVol).Reason.isEmpty());
    CPPUNIT_ASSERT(!isPendingNow(xOverVol));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    // The cap counts UTF-8 bytes: 32769 two-byte characters are over it.
    const std::u16string aWide(32769, u'é');
    const rtl::Reference<FakeDocument> xWide(new FakeDocument);
    xWide->setUserProperty(u"PythonInitScript"_ustr,
                           cpo::uno::Any(OUString(std::u16string_view(aWide))));
    const uno::Reference<sheet::XVolatileResult> xWideVol
        = callPy(mxPy, u"result=wide"_ustr, {}, xWide);
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    rtl::Reference<CapturingResultListener> xWideListener(new CapturingResultListener);
    xWideVol->addResultListener(xWideListener);
    double fWideError = 0.0;
    CPPUNIT_ASSERT(xWideListener->last() >>= fWideError);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fWideError));
    CPPUNIT_ASSERT(!detailOf(xWideVol).Reason.isEmpty());
    CPPUNIT_ASSERT(!isPendingNow(xWideVol));

    // Exactly at the cap the request goes.
    const rtl::Reference<FakeDocument> xAtCap(new FakeDocument);
    xAtCap->setUserProperty(u"PythonInitScript"_ustr,
                            cpo::uno::Any(OUString::createFromAscii(std::string(65536, 'a'))));
    callPy(mxPy, u"result=atcap"_ustr, {}, xAtCap);
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
}

// Valid UTF-16 and surrogate pairs
CPPUNIT_TEST_FIXTURE(Test, test_surrogatePairIsSent)
{
    // Passes without this change; guards the pair and range-edge boundaries of
    // firstUnpairedSurrogate. A surrogate pair is one character: code, data and the init script
    // that hold one are sent, with the character as its four UTF-8 bytes.
    const OUString sPair(u"\U0001F600"_ustr);
    const std::string aPairUtf8("\xF0\x9F\x98\x80");
    const OUString sCode(u"result=data"_ustr);
    CPPUNIT_ASSERT_EQUAL("a" + aPairUtf8, assertSent(mxPy, "a" + sPair).code);
    CPPUNIT_ASSERT_EQUAL(aPairUtf8,
                         parseJsonString(assertSent(mxPy, sCode, { cpo::uno::Any(sPair) }).data));

    // A range that holds the pair is sent too.
    const cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aPairGrid{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(sPair) },
    };
    assertSent(mxPy, sCode, { cpo::uno::Any(aPairGrid) });

    const rtl::Reference<FakeDocument> xPairInit(new FakeDocument);
    xPairInit->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(sPair));
    CPPUNIT_ASSERT_EQUAL(aPairUtf8,
                         assertSent(mxPy, sCode, {}, xPairInit).initScript.value_or("(none)"));
}

// Error cases: unpaired UTF-16 surrogates
CPPUNIT_TEST_FIXTURE(Test, test_unpairedSurrogateInCodeIsRefused)
{
    // An unpaired surrogate has no UTF-8 form. Code that holds one is not queued: the cell
    // finishes with #VALUE! whose reason is non-empty, and findUnpairedSurrogate reports the
    // argument and the first unpaired unit.
    const OUString sHigh(u'\xD83D');
    const OUString sLow(u'\xDE00');
    const OUString sPair = sHigh + sLow; // U+1F600

    // A high unit at the end, in the middle, alone, and before a pair.
    const uno::Reference<sheet::XVolatileResult> xRefusedEnd
        = assertRefused(mxPy, u"code", u'\xD83D', "a" + sHigh);
    // The UTF-8 conversion drops a trailing lone surrogate, so "a" and "a" + sHigh share their
    // bytes; hashing the surrogate in the cache key keeps the valid request "a" distinct while
    // xRefusedEnd is alive in the cache.
    CPPUNIT_ASSERT_EQUAL(std::string("a"), assertSent(mxPy, u"a"_ustr).code);
    CPPUNIT_ASSERT_EQUAL(xRefusedEnd.get(), callPy(mxPy, "a" + sHigh).get());
    // A different cell with the same refused code gets its own volatile and still queues nothing.
    CPPUNIT_ASSERT(callPy(mxPy, "a" + sHigh, {}, {}, table::CellAddress(0, 1, 0)).get()
                   != xRefusedEnd.get());
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    assertRefused(mxPy, u"code", u'\xD83D', "a" + sHigh + "b");
    const uno::Reference<sheet::XVolatileResult> xRefusedHigh
        = assertRefused(mxPy, u"code", u'\xD83D', sHigh);
    assertRefused(mxPy, u"code", u'\xD83D', sHigh + sHigh + sLow);
    // A low unit alone, before a high one, and after a pair; a high unit after a pair.
    assertRefused(mxPy, u"code", u'\xDE00', sLow);
    assertRefused(mxPy, u"code", u'\xDE00', sLow + sHigh);
    assertRefused(mxPy, u"code", u'\xDE00', sPair + sLow);
    assertRefused(mxPy, u"code", u'\xD83D', sPair + sHigh);
    // A character from just below the surrogate ranges, before the unit.
    assertRefused(mxPy, u"code", u'\xD83D', u"\uD55C" + sHigh);

    // The first and last unit of the high and of the low range.
    const uno::Reference<sheet::XVolatileResult> xRefusedD800
        = assertRefused(mxPy, u"code", u'\xD800', OUString(u'\xD800'));
    // Distinct trailing lone surrogates both convert to no UTF-8 bytes, yet get distinct cache
    // entries.
    CPPUNIT_ASSERT(xRefusedHigh.get() != xRefusedD800.get());
    assertRefused(mxPy, u"code", u'\xDBFF', OUString(u'\xDBFF'));
    assertRefused(mxPy, u"code", u'\xDC00', OUString(u'\xDC00'));
    assertRefused(mxPy, u"code", u'\xDFFF', OUString(u'\xDFFF'));
}

CPPUNIT_TEST_FIXTURE(Test, test_unpairedSurrogateInDataIsRefused)
{
    // A data argument whose text holds an unpaired surrogate is refused like code, in each shape
    // of data that carries text, and whether it is the first argument or a later one.
    const OUString sHigh(u'\xD83D');
    const OUString sLow(u'\xDE00');
    const OUString sCode(u"result=data"_ustr);
    const cpo::uno::Any aBad(sHigh);
    const cpo::uno::Sequence<cpo::uno::Any> aFlat{ cpo::uno::Any(1.0), aBad };
    const cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(u"x"_ustr) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(), aBad },
    };
    const cpo::uno::Sequence<OUString> aStrings{ u"x"_ustr, sHigh };
    for (const cpo::uno::Any& rArg :
         { aBad, cpo::uno::Any(aFlat), cpo::uno::Any(aGrid), cpo::uno::Any(aStrings) })
    {
        assertRefused(mxPy, u"data", u'\xD83D', sCode, { rArg });
        assertRefused(mxPy, u"data", u'\xD83D', sCode, { cpo::uno::Any(u"x"_ustr), rArg });
    }

    // A low surrogate after a valid pair in text data is refused too.
    assertRefused(mxPy, u"data", u'\xDE00', sCode, { cpo::uno::Any(sHigh + sLow + sLow) });
}

CPPUNIT_TEST_FIXTURE(Test, test_unpairedSurrogateInInitScriptIsRefused)
{
    // A PythonInitScript that holds an unpaired surrogate is refused. findUnpairedSurrogate
    // reports the first argument that holds one, in the order code, init script, data.
    const OUString sHigh(u'\xD83D');
    const OUString sCode(u"result=data"_ustr);
    const OUString sBadInit(u"x='\xDE00'"_ustr);
    const rtl::Reference<FakeDocument> xBadInit(new FakeDocument);
    xBadInit->setUserProperty(u"PythonInitScript"_ustr, cpo::uno::Any(sBadInit));
    const uno::Reference<sheet::XVolatileResult> xBadInitVol
        = assertRefused(mxPy, u"PythonInitScript", u'\xDE00', sCode, {}, xBadInit);
    assertRefused(mxPy, u"PythonInitScript", u'\xDE00', sCode, { cpo::uno::Any(sHigh) }, xBadInit);
    assertRefused(mxPy, u"code", u'\xD83D', sCode + sHigh, {}, xBadInit);
    assertRefused(mxPy, u"code", u'\xD83D', sCode + sHigh,
                  { cpo::uno::Any(OUString(u'\xD800')) }, xBadInit);

    // An init script over its cap is refused for its size, before its text is checked.
    const rtl::Reference<FakeDocument> xOver(new FakeDocument);
    xOver->setUserProperty(u"PythonInitScript"_ustr,
                           cpo::uno::Any(OUString(RepeatedUChar('a', 65537) + sBadInit)));
    const uno::Reference<sheet::XVolatileResult> xOverVol = callPy(mxPy, sCode, {}, xOver);
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    const OUString sOverReason = detailOf(xOverVol).Reason;
    CPPUNIT_ASSERT(!sOverReason.isEmpty());
    // Same surrogate as xBadInit, so the surrogate check would give xBadInitVol's reason.
    CPPUNIT_ASSERT(sOverReason != detailOf(xBadInitVol).Reason);
}

CPPUNIT_TEST_FIXTURE(Test, test_unpairedSurrogateIsNotRunAgain)
{
    // A refused call never queues: not in a shared session, where a finished result may run
    // again, not after its reset, not on hard recalc, and not after the retry window, when the
    // call is refused again. The caller is mxShared, so the second leg of the loop asks for the
    // shared session.
    const OUString sCode = u"result=" + OUStringChar(u'\xD800');
    for (int nSession : { 0, 1 })
    {
        pythoncompute_reset_for_tests();
        setKitSession(nSession ? "document" : "isolated");
        const uno::Reference<sheet::XVolatileResult> xVol = evalPy(mxPy, 0, sCode, {}, mxShared);
        rtl::Reference<CapturingResultListener> xVolListener(new CapturingResultListener);
        xVol->addResultListener(xVolListener);
        CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xVolListener->count());
        for (int i = 0; i < 3; ++i)
            CPPUNIT_ASSERT_EQUAL(xVol.get(), evalPy(mxPy, 0, sCode, {}, mxShared).get());
        pythoncompute_session_reset();
        CPPUNIT_ASSERT_EQUAL(xVol.get(), evalPy(mxPy, 0, sCode, {}, mxShared).get());
        CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

        // Sheet-0 hard recalc reuses the volatile and defers its #VALUE! notification without
        // queueing a request.
        const uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHard(
            xVol, uno::UNO_QUERY_THROW);
        xHard->invalidateForHardRecalc(0);
        CPPUNIT_ASSERT_EQUAL(xVol.get(), evalPy(mxPy, 0, sCode, {}, mxShared).get());
        CPPUNIT_ASSERT_EQUAL(sal_Int32(1), xVolListener->count());
        Scheduler::ProcessEventsToIdle();
        CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xVolListener->count());
        double fHardError = 0.0;
        CPPUNIT_ASSERT(xVolListener->last() >>= fHardError);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fHardError));
        CPPUNIT_ASSERT(!detailOf(xVol).Reason.isEmpty());
        CPPUNIT_ASSERT(!isPendingNow(xVol));
        CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

        pythoncompute_set_retry_ms_for_tests(0);
        const uno::Reference<sheet::XVolatileResult> xAgain = evalPy(mxPy, 0, sCode, {}, mxShared);
        CPPUNIT_ASSERT(xAgain.get() != xVol.get());
        rtl::Reference<CapturingResultListener> xListener(new CapturingResultListener);
        xAgain->addResultListener(xListener);
        double fError = 0.0;
        CPPUNIT_ASSERT(xListener->last() >>= fError);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fError));
        CPPUNIT_ASSERT(!detailOf(xAgain).Reason.isEmpty());
        CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    }
}

// Build an ok reply for request "1" with data_b64 entries aImages and optional number oResult.
std::string imageReply(std::initializer_list<std::string_view> aImages,
                       std::optional<double> oResult = std::nullopt)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", "1");
    aWriter.put("status", "ok");
    if (oResult)
        aWriter.put("result", *oResult);
    {
        auto aArray = aWriter.startArray("images");
        for (const std::string_view& rImage : aImages)
        {
            auto aEntry = aWriter.startStruct();
            aWriter.put("format", "png");
            aWriter.put("data_b64", rImage);
        }
    }
    return aWriter.finishAndGetAsStdString();
}

// Build an ok reply for request "1" using fillImages to populate the images array.
template <typename F> std::string imageReplyWith(F fillImages)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", "1");
    aWriter.put("status", "ok");
    {
        auto aArray = aWriter.startArray("images");
        fillImages(aWriter);
    }
    return aWriter.finishAndGetAsStdString();
}

// Encode rBytes as base64.
std::string base64Of(const cpo::uno::Sequence<sal_Int8>& rBytes)
{
    OStringBuffer aBuffer;
    comphelper::Base64::encode(aBuffer, rBytes);
    return std::string(std::string_view(aBuffer));
}

// Encode aText bytes as base64.
std::string base64Of(std::string_view aText)
{
    return base64Of(cpo::uno::Sequence<sal_Int8>(reinterpret_cast<const sal_Int8*>(aText.data()),
                                                 static_cast<sal_Int32>(aText.size())));
}

// Export rGraphic in the format named by aFormat.
cpo::uno::Sequence<sal_Int8> exportedBytes(const Graphic& rGraphic, std::u16string_view aFormat)
{
    GraphicFilter& rFilter = GraphicFilter::GetGraphicFilter();
    SvMemoryStream aStream;
    CPPUNIT_ASSERT_EQUAL(ERRCODE_NONE,
                         rFilter.ExportGraphic(rGraphic, u"", aStream,
                                               rFilter.GetExportFormatNumberForShortName(aFormat)));
    return cpo::uno::Sequence<sal_Int8>(static_cast<const sal_Int8*>(aStream.GetData()),
                                        static_cast<sal_Int32>(aStream.TellEnd()));
}

// Export rGraphic in format aFormat and encode as base64.
std::string exportedAs(const Graphic& rGraphic, std::u16string_view aFormat)
{
    return base64Of(exportedBytes(rGraphic, aFormat));
}

// Create a black PNG of nWidth by nHeight pixels.
cpo::uno::Sequence<sal_Int8> blackPngBytes(tools::Long nWidth, tools::Long nHeight)
{
    Bitmap aBitmap(Size(nWidth, nHeight), vcl::PixelFormat::N8_BPP, &Bitmap::GetGreyPalette(256));
    aBitmap.Erase(COL_BLACK);
    SvMemoryStream aStream;
    vcl::PngImageWriter aWriter(aStream);
    CPPUNIT_ASSERT(aWriter.write(Graphic(aBitmap)));
    return cpo::uno::Sequence<sal_Int8>(static_cast<const sal_Int8*>(aStream.GetData()),
                                        static_cast<sal_Int32>(aStream.TellEnd()));
}

// Create a base64-encoded black PNG of nWidth by nHeight pixels.
std::string blackPng(tools::Long nWidth, tools::Long nHeight)
{
    return base64Of(blackPngBytes(nWidth, nHeight));
}

// Build a base64 24-bit top-down BMP with negative height in the header.
std::string topDownBmp(sal_Int32 nWidth, sal_Int32 nHeight)
{
    constexpr sal_uInt16 nBitsPerPixel = 24;
    const sal_uInt32 nRowBytes = static_cast<sal_uInt32>((nWidth * nBitsPerPixel / 8 + 3) & ~3);
    cpo::uno::Sequence<sal_Int8> aBmp(
        static_cast<sal_Int32>(54 + nRowBytes * static_cast<sal_uInt32>(nHeight)));
    sal_Int8* pBmp = aBmp.getArray();
    const auto set32 = [pBmp](std::size_t nAt, sal_uInt32 nValue) {
        for (std::size_t nByte = 0; nByte != 4; ++nByte)
            pBmp[nAt + nByte] = static_cast<sal_Int8>(nValue >> (8 * nByte));
    };
    pBmp[0] = 'B';
    pBmp[1] = 'M';
    set32(2, static_cast<sal_uInt32>(aBmp.getLength()));
    set32(10, 54);
    set32(14, 40);
    set32(18, static_cast<sal_uInt32>(nWidth));
    set32(22, static_cast<sal_uInt32>(-nHeight));
    pBmp[26] = 1; // planes
    pBmp[28] = static_cast<sal_Int8>(nBitsPerPixel); // bits per pixel
    set32(34, nRowBytes * static_cast<sal_uInt32>(nHeight));
    set32(38, 2835);
    set32(42, 2835);
    for (sal_Int32 nAt = 54; nAt < aBmp.getLength(); ++nAt)
        pBmp[nAt] = static_cast<sal_Int8>(0x80);
    return base64Of(aBmp);
}

// Extract the Graphic from rAny, failing the test if absent.
Graphic graphicOf(const cpo::uno::Any& rAny)
{
    cpo::uno::Reference<css::graphic::XGraphic> xGraphic;
    CPPUNIT_ASSERT(rAny >>= xGraphic);
    CPPUNIT_ASSERT(xGraphic.is());
    return Graphic(xGraphic);
}

// Check that sReply is refused as #VALUE! for an invalid image, tagging failures with sRow.
void assertImageRefused(std::string_view sReply, std::string_view sRow = {})
{
    const std::string sMessage
        = sRow.empty() ? std::string(sReply.substr(0, 200)) : std::string(sRow);
    const ReplyResult aRes = co::pythoncompute::jsonResultToAny(sReply);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(sMessage, ResultKind::ImageRefused, aRes.eKind);
    double fErr = 0;
    CPPUNIT_ASSERT_MESSAGE(sMessage, aRes.aValue >>= fErr);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(sMessage, FormulaError::NoValue, GetDoubleErrorValue(fErr));
}

// Image results
// An ok reply with one image should decode to a bitmap graphic of the expected size.
CPPUNIT_TEST_FIXTURE(Test, test_imageResultIsGraphic)
{
    const ReplyResult aRes = co::pythoncompute::jsonResultToAny(imageReply({ kPngTallB64 }));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);

    const Graphic aGraphic = graphicOf(aRes.aValue);
    CPPUNIT_ASSERT_EQUAL(GraphicType::Bitmap, aGraphic.GetType());
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), aGraphic.GetSizePixel());
}

// A reply with both an image and a result value should return the image.
CPPUNIT_TEST_FIXTURE(Test, test_imageWinsOverResult)
{
    const ReplyResult aRes = co::pythoncompute::jsonResultToAny(imageReply({ kPngTallB64 }, 7.0));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), graphicOf(aRes.aValue).GetSizePixel());
}

// A reply with several images should return only the first image.
CPPUNIT_TEST_FIXTURE(Test, test_imageFirstOfSeveral)
{
    const ReplyResult aRes
        = co::pythoncompute::jsonResultToAny(imageReply({ kPngWideB64, kPngTallB64 }));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);

    // 10x1 is the first image, 1x2 is the second.
    CPPUNIT_ASSERT_EQUAL(Size(10, 1), graphicOf(aRes.aValue).GetSizePixel());
}

// An empty images array with a null result should produce an empty cell.
CPPUNIT_TEST_FIXTURE(Test, test_imageEmptyArrayIsNoImage)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", "1");
    aWriter.put("status", "ok");
    aWriter.putNull("result");
    {
        auto aArray = aWriter.startArray("images");
    }
    const ReplyResult aRes = co::pythoncompute::jsonResultToAny(aWriter.finishAndGetAsStdString());
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(OUString(), aRes.aValue.get<OUString>());
}

// A top-down BMP with a negative header height should decode normally.
CPPUNIT_TEST_FIXTURE(Test, test_imageTopDownBmp)
{
    const ReplyResult aRes = co::pythoncompute::jsonResultToAny(imageReply({ topDownBmp(2, 3) }));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(Size(2, 3), graphicOf(aRes.aValue).GetSizePixel());
}

// Error cases: malformed JSON and reply structure
// An error reply should return #VALUE! even when it also carries a valid image.
CPPUNIT_TEST_FIXTURE(Test, test_imageErrorReplyHasNoImage)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", "1");
    aWriter.put("status", "error");
    aWriter.put("error", "boom");
    {
        auto aArray = aWriter.startArray("images");
        auto aEntry = aWriter.startStruct();
        aWriter.put("data_b64", kPngTallB64);
    }
    const ReplyResult aRes = co::pythoncompute::jsonResultToAny(aWriter.finishAndGetAsStdString());
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(u"boom"_ustr, aRes.sError);
    double fErr = 0;
    CPPUNIT_ASSERT(aRes.aValue >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
}

// Malformed JSON after a valid first image entry should still reject the reply.
CPPUNIT_TEST_FIXTURE(Test, test_imagesMalformedIsError)
{
    const std::string aReply = imageReply({ kPngTallB64, kPngWideB64 });
    const auto withTail = [&aReply](std::string_view aTail) {
        std::string aWithTail(aReply);
        aWithTail.insert(aReply.rfind(']'), aTail);
        return aWithTail;
    };
    for (const char* pTail : { ",", R"(,{"a": })" })
    {
        const ReplyResult aRes = co::pythoncompute::jsonResultToAny(withTail(pTail));
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pTail, ResultKind::ServiceError, aRes.eKind);
        double fErr = 0;
        CPPUNIT_ASSERT_MESSAGE(pTail, aRes.aValue >>= fErr);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pTail, FormulaError::NoValue, GetDoubleErrorValue(fErr));
    }
}

// A first image entry without a non-empty data_b64 string should return #VALUE! even when
// a later entry is valid.
CPPUNIT_TEST_FIXTURE(Test, test_imageEntryWithoutDataIsError)
{
    const std::pair<std::string_view, void (*)(tools::JsonWriter&)> aRows[]
        = { { "string entry", [](tools::JsonWriter& rW) { rW.putSimpleValue(u"a"); } },
            { "no data_b64",
              [](tools::JsonWriter& rW) {
                  auto aEntry = rW.startStruct();
                  rW.put("format", "png");
              } },
            { "null data_b64",
              [](tools::JsonWriter& rW) {
                  auto aEntry = rW.startStruct();
                  rW.putNull("data_b64");
              } },
            { "number data_b64",
              [](tools::JsonWriter& rW) {
                  auto aEntry = rW.startStruct();
                  rW.put("data_b64", 5);
              } },
            { "empty data_b64",
              [](tools::JsonWriter& rW) {
                  auto aEntry = rW.startStruct();
                  rW.put("data_b64", "");
              } } };
    for (const auto& [sRow, pFirst] : aRows)
    {
        assertImageRefused(imageReplyWith([pFirst](tools::JsonWriter& rW) {
                               pFirst(rW);
                               auto aGood = rW.startStruct();
                               rW.put("data_b64", kPngTallB64);
                           }),
                           sRow);
    }
}

// Error cases: bad base64 and refused formats
// Base64 with a bad character, bad padding, whitespace, or a cut-off group should return
// #VALUE! even when a later entry is valid.
CPPUNIT_TEST_FIXTURE(Test, test_imageCorruptBase64IsError)
{
    std::string aGarbled(kPngTallB64);
    aGarbled.replace(8, 4, "!!!!");
    const std::string aGarbageAfter = std::string(kPngTallB64) + "!!!!";
    const std::string aTruncated(kPngTallB64, 10);
    // Insert four whitespace chars to keep length a multiple of four.
    const std::string aSpaced = std::string(kPngTallB64).insert(4, " \n\t ");
    // Insert four URL-safe chars to keep length a multiple of four.
    const std::string aUrlSafe = std::string(kPngTallB64).insert(4, "-_-_");
    // Use a BMP ending in "==" to test invalid trailing padding and suffix groups.
    const std::string aBmp = topDownBmp(1, 1);
    CPPUNIT_ASSERT(aBmp.ends_with("=="));
    // Turn "==" into "AA" and append "A===" to make three trailing pads the only fault.
    const std::string aThreePads = aBmp.substr(0, aBmp.size() - 2) + "AAA===";
    // Test an unpadded BMP with one extra trailing character or '='.
    const std::string aUnpadded = topDownBmp(2, 3); // 78 bytes, 104 characters, no '='
    const std::pair<std::string_view, std::string> aRows[]
        = { { "garbled", aGarbled },
            { "garbage after", aGarbageAfter },
            { "truncated", aTruncated },
            { "space", aSpaced },
            { "URL-safe", aUrlSafe },
            { "AA=A after the pad", aBmp + "AA=A" },
            { "AAAA after the pad", aBmp + "AAAA" },
            { "A=== after the pad", aBmp + "A===" },
            { "three pads", aThreePads },
            { "one character after", aUnpadded + "A" },
            { "one pad after", aUnpadded + "=" } };
    for (const auto& [sRow, rBad] : aRows)
        assertImageRefused(imageReply({ rBad, kPngTallB64 }), sRow);
}

// Valid base64 that is not an image should return #VALUE! without falling back to a result
// value.
CPPUNIT_TEST_FIXTURE(Test, test_imageNotDecodableIsError)
{
    // Base64 of "hello" without and with a numeric result.
    assertImageRefused(imageReply({ "aGVsbG8=" }));

    assertImageRefused(imageReply({ "aGVsbG8=" }, 7.0));
}

// Unsupported image formats WMF, SVG, SVGZ, TIFF, GIF, and WebP should return #VALUE!.
CPPUNIT_TEST_FIXTURE(Test, test_imageRefusedFormatIsError)
{
    GDIMetaFile aMtf;
    aMtf.AddAction(new MetaRectAction(tools::Rectangle(0, 0, 100, 100)));
    aMtf.SetPrefSize(Size(100, 100));
    aMtf.SetPrefMapMode(MapMode(MapUnit::Map100thMM));
    Bitmap aBitmap(Size(2, 2), vcl::PixelFormat::N24_BPP);
    aBitmap.Erase(COL_BLACK);
    const std::pair<std::string_view, std::string> aRows[]
        = { { "WMF", exportedAs(Graphic(aMtf), u"WMF") },
            { "SVG", base64Of(R"(<svg xmlns="http://www.w3.org/2000/svg" )"
                              R"(width="10" height="10">)"
                              R"(<rect width="10" height="10"/></svg>)") },
            { "SVGZ",
              std::string("H4sIAAAAAAAAA7MpLktXqMjNySu2VcooKSmw0tcvLy/XKzfWyy9K1zcyMDDQB6pQUijP"
                          "TCnJsFUyNFBSyEjNTM8oAbPtbIpSk0twSOrb2YD02gEAJzw/6WMAAAA=") },
            { "TIFF", exportedAs(Graphic(aBitmap), u"TIF") },
            { "GIF", exportedAs(Graphic(aBitmap), u"GIF") },
            { "WebP", exportedAs(Graphic(aBitmap), u"WEBP") } };
    for (const auto& [sRow, rImage] : aRows)
        assertImageRefused(imageReply({ rImage }), sRow);
}

// Error cases: size, pixel, and chunk limits
// An image at the 4096x4096 pixel limit should decode, and one pixel wider should return
// #VALUE!.
CPPUNIT_TEST_FIXTURE(Test, test_imagePixelLimit)
{
    const ReplyResult aRes
        = co::pythoncompute::jsonResultToAny(imageReply({ blackPng(4096, 4096) }));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, aRes.eKind);
    CPPUNIT_ASSERT_EQUAL(Size(4096, 4096), graphicOf(aRes.aValue).GetSizePixel());

    assertImageRefused(imageReply({ blackPng(4097, 4096) }));
}

// Base64 data at 16 MiB should be checked and refused permanently, while one byte over
// should fail as a transient #VALUE!.
CPPUNIT_TEST_FIXTURE(Test, test_imageByteLimit)
{
    // 16 MiB of valid base64 passes the byte limit and fails as non-image data.
    constexpr std::size_t nLimit = 16 * 1024 * 1024;
    assertImageRefused(imageReply({ std::string(nLimit, 'A') }), "16 MiB");

    // One byte over the limit fails as transient before the base64 length check runs.
    const ReplyResult aRes
        = co::pythoncompute::jsonResultToAny(imageReply({ std::string(nLimit + 1, 'A') }));
    CPPUNIT_ASSERT_EQUAL(ResultKind::TransientError, aRes.eKind);
    double fErr = 0;
    CPPUNIT_ASSERT(aRes.aValue >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
}

}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
