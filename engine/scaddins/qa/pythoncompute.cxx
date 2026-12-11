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
#include <cpo/uno/Reference.hxx>
#include <cpo/uno/TypeClass.hpp>
#include <cpo/uno/XInterface.hpp>

#include <osl/process.h>
#include <comphelper/base64.hxx>
#include <comphelper/processfactory.hxx>
#include <cppuhelper/implbase.hxx>
#include <formula/errorcodes.hxx>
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

// Queued request captured by the test callback. Empty id means none.
struct TakenRequest
{
    OUString id;
    std::string code;
    std::string data;
    bool hasData = false;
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
    return 1;
}

void testWakeup() { ++g_nWakeups; }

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

// Build an error reply for sId with error text sError and an optional transient flag.
std::string errorReply(std::string_view sId, std::string_view sError, bool bTransient = false)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", sId);
    aWriter.put("status", "error");
    aWriter.put("error", sError);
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
}

void Test::tearDown()
{
    pythoncompute_reset_for_tests();
    takeLastEmit();
    mxAddIn.clear();
    mxPy.clear();
    setKitBrokers(false);
    test::BootstrapFixture::tearDown();
}

CPPUNIT_TEST_FIXTURE(Test, test_emptyCodeThrows)
{
    try
    {
        mxPy->getPy(cellA1(), u""_ustr, {});
        CPPUNIT_FAIL("expected IllegalArgumentException");
    }
    catch (const lang::IllegalArgumentException& rEx)
    {
        // Parameter 0 is the hidden caller cell. Code is parameter 1.
        CPPUNIT_ASSERT_EQUAL(sal_Int16(1), rEx.ArgumentPosition);
    }
    CPPUNIT_ASSERT_THROW(mxPy->getPython(cellA1(), u""_ustr, {}), lang::IllegalArgumentException);
}

CPPUNIT_TEST_FIXTURE(Test, test_displayNames)
{
    CPPUNIT_ASSERT_EQUAL(u"getPy"_ustr, mxAddIn->getProgrammaticFuntionName(u"PY"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"getPython"_ustr, mxAddIn->getProgrammaticFuntionName(u"PYTHON"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"PY"_ustr, mxAddIn->getDisplayFunctionName(u"getPy"_ustr));
    CPPUNIT_ASSERT_EQUAL(u"PYTHON"_ustr, mxAddIn->getDisplayFunctionName(u"getPython"_ustr));
    // Parameter 0 is the hidden caller cell. Code is 1 and data is 2.
    CPPUNIT_ASSERT(mxAddIn->getDisplayArgumentName(u"getPy"_ustr, 0).isEmpty());
    CPPUNIT_ASSERT_EQUAL(u"code"_ustr, mxAddIn->getDisplayArgumentName(u"getPy"_ustr, 1));
    CPPUNIT_ASSERT_EQUAL(u"data"_ustr, mxAddIn->getDisplayArgumentName(u"getPy"_ustr, 2));
    CPPUNIT_ASSERT(mxAddIn->getArgumentDescription(u"getPy"_ustr, 0).isEmpty());
    CPPUNIT_ASSERT(!mxAddIn->getArgumentDescription(u"getPy"_ustr, 1).isEmpty());
    CPPUNIT_ASSERT(!mxAddIn->getArgumentDescription(u"getPy"_ustr, 2).isEmpty());
}

CPPUNIT_TEST_FIXTURE(Test, test_getPyReturnsVolatile)
{
    cpo::uno::Any aRet = mxPy->getPy(cellA1(), u"result=1"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(aRet >>= xVol);
    CPPUNIT_ASSERT(xVol.is());

    cpo::uno::Any aRet2 = mxPy->getPython(cellA1(), u"result=1"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol2;
    CPPUNIT_ASSERT(aRet2 >>= xVol2);
    CPPUNIT_ASSERT(xVol2.is());
}

CPPUNIT_TEST_FIXTURE(Test, test_noKitRequestStaysQueued)
{
    // T7: before the kit installs a wakeup (on-load recalc) the request is queued, not
    // failed; the first drain after load sends it.
    cpo::uno::Any aRet = mxPy->getPy(cellA1(), u"result=1"_ustr, {});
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
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=desktop"_ustr, {}) >>= xVol);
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
    mxPy->getPy(cellA1(), u"result=w1"_ustr, {});
    CPPUNIT_ASSERT_EQUAL(1, g_nWakeups);
    mxPy->getPy(cellA1(), u"result=w2"_ustr, {}); // the kit has not drained
    CPPUNIT_ASSERT_EQUAL(2, g_nWakeups);
    mxPy->getPy(cellA1(), u"result=w2"_ustr, {});
    CPPUNIT_ASSERT_EQUAL(2, g_nWakeups);
    takeLastEmit();
    CPPUNIT_ASSERT_EQUAL(size_t(2), g_aTaken.size());
}

CPPUNIT_TEST_FIXTURE(Test, test_undeliveredRequestsRequeuedInOrder)
{
    mxPy->getPy(cellA1(), u"result=q1"_ustr, {});
    mxPy->getPy(cellA1(), u"result=q2"_ustr, {});
    mxPy->getPy(cellA1(), u"result=q3"_ustr, {});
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
        CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=same"_ustr, {}) >>= xVol);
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
    mxPy->getPy(cellA1(), u"result=outer"_ustr, {});
    auto cb = [](void* pPy, const pythoncompute_request*) -> int {
        SolarMutexGuard aGuard; // like any Calc caller
        static_cast<org::collaboraoffice::sheet::addin::XPythonComputeFunctions*>(pPy)->getPy(
            cellA1(), u"result=inner"_ustr, {});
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

    cpo::uno::Any aRet = mxPy->getPy(cellA1(), u"result=1+1"_ustr, {});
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

    cpo::uno::Any aRet = mxPy->getPy(cellA1(), u"result=err"_ustr, {});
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
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=err"_ustr, {}) >>= xAgain);
    CPPUNIT_ASSERT_EQUAL(xVol.get(), xAgain.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());
}

CPPUNIT_TEST_FIXTURE(Test, test_lateResultOfOldRequestKeepsNewEntry)
{
    // T3: same key; the old request failed transiently and a new one is pending. A second
    // (duplicate) result for the old id must not touch the new entry; the new result lands.
    pythoncompute_set_retry_ms_for_tests(0);
    uno::Reference<sheet::XVolatileResult> xVol1;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=t3"_ustr, {}) >>= xVol1);
    const OUString sId1 = takeEmittedId();
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(sId1, u"x"_ustr));

    uno::Reference<sheet::XVolatileResult> xVol2;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=t3"_ustr, {}) >>= xVol2);
    const OUString sId2 = takeEmittedId();
    CPPUNIT_ASSERT(sId1 != sId2);

    CPPUNIT_ASSERT_EQUAL(0, completeOk(sId1, 1));
    uno::Reference<sheet::XVolatileResult> xAgain;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=t3"_ustr, {}) >>= xAgain);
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
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=transient"_ustr, {}) >>= xKeep);
    const OUString sId = takeLastEmit().id;
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(sId, u"Python compute timed out"_ustr));

    for (int i = 0; i < 10; ++i)
        mxPy->getPy(cellA1(), u"result=transient"_ustr, {});
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    pythoncompute_set_retry_ms_for_tests(0);
    uno::Reference<sheet::XVolatileResult> xKeep2;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=transient2"_ustr, {}) >>= xKeep2);
    const OUString sId2 = takeLastEmit().id;
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(sId2, u"x"_ustr));
    mxPy->getPy(cellA1(), u"result=transient2"_ustr, {});
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
}

CPPUNIT_TEST_FIXTURE(Test, test_completeWithValidIdButMalformedResult)
{
    // K-1: the id decodes but a later field does not (a lone surrogate). The pending cell
    // finishes #VALUE! at once; it does not stay #BUSY! (no other reply will come).
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=lone"_ustr, {}) >>= xVol);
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
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result='#BUSY!'"_ustr, {}) >>= xVol);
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
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=deep"_ustr, {}) >>= xVol);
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
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=deep"_ustr, {}) >>= xAgain);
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
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), oversizeCode(kOversizeRequestBytes), {}) >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    double f = 0;
    CPPUNIT_ASSERT(xLis->last() >>= f);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(f));
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    // Transient: a cap raised later (the kit installs after a load-time recalc) lets it go.
    pythoncompute_set_max_payload_bytes(2 * kOversizeRequestBytes);
    pythoncompute_set_retry_ms_for_tests(0);
    mxPy->getPy(cellA1(), oversizeCode(kOversizeRequestBytes), {});
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
    takeLastEmit();

    // The payload cap counts code (11 bytes) plus data JSON (1 byte), excluding id and framing.
    // A cap of 11 should refuse and 12 should queue.
    pythoncompute_set_max_payload_bytes(11);
    mxPy->getPy(cellA1(), u"result=data"_ustr, { cpo::uno::Any(7.0) });
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());

    pythoncompute_set_max_payload_bytes(12);
    mxPy->getPy(cellA1(), u"result=data"_ustr, { cpo::uno::Any(7.0) });
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_queued_count_for_tests());
}

// Past 64 x max_payload_bytes (at least 1 GiB) of held requests, a new request should fail
// with transient #N/A and retry once a result frees room after the retry window.
CPPUNIT_TEST_FIXTURE(Test, test_heldBytesBackstopFailsTransient)
{
    const OUString sPad = OUString::createFromAscii(std::string(1000, 'x'));
    auto code = [&](int i) -> OUString { return "result=" + OUString::number(100 + i) + "#" + sPad; };
    mxPy->getPy(cellA1(), code(0), {});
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
        CPPUNIT_ASSERT(mxPy->getPy(cellA1(), code(i), {}) >>= xVol);
        aKeep.push_back(xVol);
    }
    CPPUNIT_ASSERT_EQUAL(64, pythoncompute_queued_count_for_tests());

    uno::Reference<sheet::XVolatileResult> xOver;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), code(65), {}) >>= xOver);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xOver->addResultListener(xLis);
    CPPUNIT_ASSERT_EQUAL(cpo::uno::TypeClass_VOID, xLis->last().getValueTypeClass()); // #N/A
    CPPUNIT_ASSERT_EQUAL(64, pythoncompute_queued_count_for_tests());

    // One result frees room: the retry is queued.
    const OUString sOne = takeLastEmit().id; // hands off 16, last of them
    CPPUNIT_ASSERT_EQUAL(1, completeOk(sOne, 1));
    uno::Reference<sheet::XVolatileResult> xRetry;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), code(65), {}) >>= xRetry);
    CPPUNIT_ASSERT(xRetry != xOver);
    CPPUNIT_ASSERT_EQUAL(64 - 16 + 1, pythoncompute_queued_count_for_tests());
}

CPPUNIT_TEST_FIXTURE(Test, test_handOffBudgetHoldsRequestsUntilResults)
{
    // The kit gets requests while those it holds total at most 16 x max_payload_bytes.
    // The rest wait (#BUSY!, never refused) and go, oldest first, as results come.
    const OUString sPad = OUString::createFromAscii(std::string(400, 'x'));
    auto code = [&](int i) -> OUString { return "result=" + OUString::number(10 + i) + "#" + sPad; };
    mxPy->getPy(cellA1(), code(0), {});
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
        CPPUNIT_ASSERT(mxPy->getPy(cellA1(), code(i), {}) >>= xVol);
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
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=lis"_ustr, {}) >>= xVol);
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
        cpo::uno::Any aRet = mxPy->getPy(cellA1(), sCode, {});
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

    cpo::uno::Any aRet1 = mxPy->getPy(cellA1(), u"result=identity"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol1;
    CPPUNIT_ASSERT(aRet1 >>= xVol1);
    CPPUNIT_ASSERT(xVol1.is());
    const TakenRequest emit1 = takeLastEmit();
    CPPUNIT_ASSERT(!emit1.id.isEmpty());

    cpo::uno::Any aRet2 = mxPy->getPy(cellA1(), u"result=identity"_ustr, {});
    uno::Reference<sheet::XVolatileResult> xVol2;
    CPPUNIT_ASSERT(aRet2 >>= xVol2);
    CPPUNIT_ASSERT(xVol2.is());
    CPPUNIT_ASSERT_EQUAL(xVol1.get(), xVol2.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    cpo::uno::Sequence<cpo::uno::Any> aData{ cpo::uno::Any(sal_Int32(7)) };
    cpo::uno::Any aRet3 = mxPy->getPy(cellA1(), u"result=identity"_ustr, aData);
    uno::Reference<sheet::XVolatileResult> xVol3;
    CPPUNIT_ASSERT(aRet3 >>= xVol3);
    CPPUNIT_ASSERT(xVol3.is());
    CPPUNIT_ASSERT(xVol3.get() != xVol1.get());
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
}

// Code should stay raw UTF-8 without escaping quotes, backslashes, newlines, or non-ASCII.
CPPUNIT_TEST_FIXTURE(Test, test_requestCodeIsRawUtf8)
{
    mxPy->getPy(cellA1(), u"s = \"id\"\nresult = s + '\\\\\u00e9'"_ustr, {});
    CPPUNIT_ASSERT_EQUAL(std::string("s = \"id\"\nresult = s + '\\\\\xC3\xA9'"),
                         takeLastEmit().code);
}

// An empty data argument should send null data and differ from omitting the data argument.
CPPUNIT_TEST_FIXTURE(Test, test_requestKeyDistinguishesNullAndNoData)
{
    uno::Reference<sheet::XVolatileResult> xNull;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=x"_ustr, { cpo::uno::Any() }) >>= xNull);
    const TakenRequest aNull = takeLastEmit();
    CPPUNIT_ASSERT(!aNull.id.isEmpty());
    CPPUNIT_ASSERT(aNull.hasData);
    CPPUNIT_ASSERT_EQUAL(std::string("null"), aNull.data);

    uno::Reference<sheet::XVolatileResult> xNone;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=x"_ustr, {}) >>= xNone);
    const TakenRequest aNone = takeLastEmit();
    CPPUNIT_ASSERT(!aNone.id.isEmpty());
    CPPUNIT_ASSERT(!aNone.hasData);
    CPPUNIT_ASSERT(xNull.get() != xNone.get());
}

// Concatenated code and data bytes that match another call's code should not collide in cache.
CPPUNIT_TEST_FIXTURE(Test, test_requestKeySeparatesCodeFromData)
{
    uno::Reference<sheet::XVolatileResult> xJoined;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=1null"_ustr, {}) >>= xJoined);
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());

    uno::Reference<sheet::XVolatileResult> xSplit;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=1"_ustr, { cpo::uno::Any() }) >>= xSplit);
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
        cpo::uno::Any aRet = mxPy->getPy(cellA1(), sCode, {});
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
    cpo::uno::Any aRet0 = mxPy->getPy(cellA1(), u"result=pressure_0"_ustr, {});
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
        cpo::uno::Any aRet = mxPy->getPy(cellA1(), u"result=lapse"_ustr, {});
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
    cpo::uno::Any aRet2 = mxPy->getPy(cellA1(), u"result=lapse"_ustr, {});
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
        CPPUNIT_ASSERT(mxPy->getPy(rCell, u"result=rand"_ustr, {}) >>= xVol);
        CPPUNIT_ASSERT(xVol.is());
        CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
        for (const auto& xPrev : aVols)
            CPPUNIT_ASSERT(xVol.get() != xPrev.get());
        aVols.push_back(xVol);
    }

    // Repeating the same call at the first cell should hit its cache entry.
    uno::Reference<sheet::XVolatileResult> xAgain;
    CPPUNIT_ASSERT(mxPy->getPy(aCells[0], u"result=rand"_ustr, {}) >>= xAgain);
    CPPUNIT_ASSERT_EQUAL(aVols[0].get(), xAgain.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    // Two distinct formulas in the same cell should stay cached independently.
    uno::Reference<sheet::XVolatileResult> xOtherCall;
    CPPUNIT_ASSERT(mxPy->getPy(aCells[0], u"result=other"_ustr, {}) >>= xOtherCall);
    CPPUNIT_ASSERT(xOtherCall.get() != aVols[0].get());
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
    uno::Reference<sheet::XVolatileResult> xFirstStillCached;
    CPPUNIT_ASSERT(mxPy->getPy(aCells[0], u"result=rand"_ustr, {}) >>= xFirstStillCached);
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
    CPPUNIT_ASSERT(mxPy->getPy(aSheet0A1, u"result=1"_ustr, {}) >>= xVol0);
    rtl::Reference<CapturingResultListener> xLis0(new CapturingResultListener);
    xVol0->addResultListener(xLis0);
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 10));

    uno::Reference<sheet::XVolatileResult> xVol1;
    CPPUNIT_ASSERT(mxPy->getPy(aSheet1A1, u"result=1"_ustr, {}) >>= xVol1);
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
    CPPUNIT_ASSERT(mxPy->getPy(aSheet0A1, u"result=1"_ustr, {}) >>= xStill0);
    CPPUNIT_ASSERT_EQUAL(xVol0.get(), xStill0.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    // Hard-recalculating sheet 1 should reuse its result object and defer #BUSY!.
    xHard1->invalidateForHardRecalc(1);
    uno::Reference<sheet::XVolatileResult> xRerun1;
    CPPUNIT_ASSERT(mxPy->getPy(aSheet1A1, u"result=1"_ustr, {}) >>= xRerun1);
    CPPUNIT_ASSERT_EQUAL(xVol1.get(), xRerun1.get());
    const OUString sRerunId1 = takeEmittedId();
    // Before deferred events run, only the initial Busy and 20 were delivered.
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), xLis1->count());

    Scheduler::ProcessEventsToIdle();
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), xLis1->count());
    double fBusy = 0.0;
    CPPUNIT_ASSERT(xLis1->last() >>= fBusy);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, GetDoubleErrorValue(fBusy));

    CPPUNIT_ASSERT_EQUAL(1, completeOk(sRerunId1, 25));
    CPPUNIT_ASSERT_EQUAL(sal_Int32(4), xLis1->count());
    double fVal1 = 0.0;
    CPPUNIT_ASSERT(xLis1->last() >>= fVal1);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(25.0, fVal1, 1e-12);

    // Full hard recalculation (-1) invalidates sheet 0. A reply arriving first should win over
    // the deferred #BUSY!.
    xHard0->invalidateForHardRecalc(-1);
    uno::Reference<sheet::XVolatileResult> xRerun0;
    CPPUNIT_ASSERT(mxPy->getPy(aSheet0A1, u"result=1"_ustr, {}) >>= xRerun0);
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
    CPPUNIT_ASSERT(mxPy->getPy(aA1, u"result=pend"_ustr, {}) >>= xVol);
    rtl::Reference<CapturingResultListener> xLis(new CapturingResultListener);
    xVol->addResultListener(xLis);
    const OUString sId1 = takeEmittedId();

    uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHard(
        xVol, uno::UNO_QUERY_THROW);
    xHard->invalidateForHardRecalc(-1);

    uno::Reference<sheet::XVolatileResult> xSamePending;
    CPPUNIT_ASSERT(mxPy->getPy(aA1, u"result=pend"_ustr, {}) >>= xSamePending);
    CPPUNIT_ASSERT_EQUAL(xVol.get(), xSamePending.get());
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    CPPUNIT_ASSERT_EQUAL(1, completeOk(sId1, 1));
    uno::Reference<sheet::XVolatileResult> xRerun;
    CPPUNIT_ASSERT(mxPy->getPy(aA1, u"result=pend"_ustr, {}) >>= xRerun);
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
    CPPUNIT_ASSERT(mxPy->getPy(aA2, u"result=err"_ustr, {}) >>= xVolErr);
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(takeEmittedId(), u"timeout"_ustr));
    mxPy->getPy(aA2, u"result=err"_ustr, {});
    CPPUNIT_ASSERT(takeLastEmit().id.isEmpty());

    uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHardErr(
        xVolErr, uno::UNO_QUERY_THROW);
    xHardErr->invalidateForHardRecalc(0);
    uno::Reference<sheet::XVolatileResult> xErrRerun;
    CPPUNIT_ASSERT(mxPy->getPy(aA2, u"result=err"_ustr, {}) >>= xErrRerun);
    CPPUNIT_ASSERT_EQUAL(xVolErr.get(), xErrRerun.get());
    CPPUNIT_ASSERT(!takeLastEmit().id.isEmpty());
}

// Hard-recalculating a superseded result object should not invalidate the newer cached entry.
CPPUNIT_TEST_FIXTURE(Test, test_hardRecalcIgnoresSupersededVolatile)
{
    pythoncompute_set_retry_ms_for_tests(0);
    const table::CellAddress aA3(0, 0, 2);
    uno::Reference<sheet::XVolatileResult> xOldVol;
    CPPUNIT_ASSERT(mxPy->getPy(aA3, u"result=stale"_ustr, {}) >>= xOldVol);
    CPPUNIT_ASSERT_EQUAL(1, completeTransient(takeEmittedId(), u"timeout"_ustr));
    uno::Reference<sheet::XVolatileResult> xNewVol;
    CPPUNIT_ASSERT(mxPy->getPy(aA3, u"result=stale"_ustr, {}) >>= xNewVol);
    CPPUNIT_ASSERT(xNewVol.get() != xOldVol.get());
    CPPUNIT_ASSERT_EQUAL(1, completeOk(takeEmittedId(), 7));

    uno::Reference<org::collaboraoffice::sheet::XVolatileResultHardRecalc> xHardOld(
        xOldVol, uno::UNO_QUERY_THROW);
    xHardOld->invalidateForHardRecalc(-1);
    uno::Reference<sheet::XVolatileResult> xStillNew;
    CPPUNIT_ASSERT(mxPy->getPy(aA3, u"result=stale"_ustr, {}) >>= xStillNew);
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

    // Typed matrix / vector paths — 1×N / N×1 flatten like Any grids / Classic.
    cpo::uno::Sequence<double> aDRow{ 1.0, 2.0, 3.0 };
    CPPUNIT_ASSERT_EQUAL(u"[ 1, 2, 3]"_ustr, dataJson(cpo::uno::Any(aDRow)));

    cpo::uno::Sequence<cpo::uno::Sequence<double>> aDRowGrid{
        cpo::uno::Sequence<double>{ 1.0, 2.0, 3.0 },
    };
    CPPUNIT_ASSERT_EQUAL(u"[ 1, 2, 3]"_ustr, dataJson(cpo::uno::Any(aDRowGrid)));

    cpo::uno::Sequence<cpo::uno::Sequence<double>> aDColGrid{
        cpo::uno::Sequence<double>{ 1.0 },
        cpo::uno::Sequence<double>{ 2.0 },
        cpo::uno::Sequence<double>{ 3.0 },
    };
    CPPUNIT_ASSERT_EQUAL(u"[ 1, 2, 3]"_ustr, dataJson(cpo::uno::Any(aDColGrid)));

    cpo::uno::Sequence<cpo::uno::Sequence<double>> aDGrid{
        cpo::uno::Sequence<double>{ 1.0, 2.0 },
        cpo::uno::Sequence<double>{ 3.0, 4.0 },
    };
    CPPUNIT_ASSERT_EQUAL(u"[ [ 1, 2], [ 3, 4]]"_ustr, dataJson(cpo::uno::Any(aDGrid)));

    // Calc ranges are Sequence<Sequence<Any>> — must not emit null.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aRowGrid{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(2.0),
                                           cpo::uno::Any(3.0) }
    };
    cpo::uno::Any aRowAny;
    aRowAny <<= aRowGrid;
    CPPUNIT_ASSERT_EQUAL(u"[ 1, 2, 3]"_ustr, dataJson(aRowAny));

    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aColGrid{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(2.0) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(3.0) },
    };
    cpo::uno::Any aColAny;
    aColAny <<= aColGrid;
    CPPUNIT_ASSERT_EQUAL(u"[ 1, 2, 3]"_ustr, dataJson(aColAny));

    // Non-flattened 2×2 mixed Any grid (production Calc shape).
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

    // Multiple AddIn ranges → JSON array of grids (each range may flatten).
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
    auto itOuter = aMultiTree.begin();
    CPPUNIT_ASSERT_EQUAL(size_t(2), itOuter->second.size());
    auto itRowA = itOuter->second.begin();
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, itRowA->second.get_value<double>(), 1e-12);
    ++itRowA;
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, itRowA->second.get_value<double>(), 1e-12);
    ++itOuter;
    CPPUNIT_ASSERT_EQUAL(size_t(2), itOuter->second.size());
    auto itRowB = itOuter->second.begin();
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.0, itRowB->second.get_value<double>(), 1e-12);
    ++itRowB;
    CPPUNIT_ASSERT_DOUBLES_EQUAL(4.0, itRowB->second.get_value<double>(), 1e-12);
}

CPPUNIT_TEST_FIXTURE(Test, test_jsonRejectsInvalidUtf8)
{
    using co::pythoncompute::ResultKind;
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;
    // Overlong NUL, a UTF-16 surrogate, and a code point above U+10FFFF.
    for (const char* pBad : { "\xC0\x80", "\xED\xA0\x80", "\xF4\x90\x80\x80" })
    {
        const std::string sJson
            = std::string(R"({"id":"1","status":"error","error":"x)") + pBad + "\"}";
        CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(sJson, aOut, sErr));
    }
    // An overlong NUL should be rejected in the result, a key, or an unknown member's string.
    for (const char* pJson : { "{\"id\":\"1\",\"result\":\"\xC0\x80\"}",
                               "{\"id\":\"1\",\"result\":1,\"\xC0\x80\":0}",
                               "{\"id\":\"1\",\"result\":1,\"stdout\":\"\xC0\x80\"}" })
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pJson, ResultKind::ServiceError,
                                     jsonResultToAny(pJson, aOut, sErr));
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
                             jsonResultToAny(aWriter.finishAndGetAsStdString(), aOut, sErr));
    }
    // Valid multi-byte text still parses.
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError,
                         jsonResultToAny("{\"id\":\"1\",\"status\":\"error\",\"error\":"
                                         "\"\xC3\xA9\xF0\x9F\x98\x80\"}",
                                         aOut, sErr));
    CPPUNIT_ASSERT_EQUAL(OUString::fromUtf8("\xC3\xA9\xF0\x9F\x98\x80"), sErr);
}

CPPUNIT_TEST_FIXTURE(Test, test_jsonResultToAny)
{
    // Every kind fills aOut with a cell value; each case checks both the kind and the value.
    using co::pythoncompute::jsonResultToAny;

    cpo::uno::Any aOut;
    OUString sErr;
    double fErr = 0.0;

    OUString s;

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":3.5})", aOut, sErr));
    double f = 0.0;
    CPPUNIT_ASSERT(aOut >>= f);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.5, f, 1e-12);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":true})", aOut, sErr));
    bool b = false;
    CPPUNIT_ASSERT(aOut >>= b);
    CPPUNIT_ASSERT(b);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":false})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= b);
    CPPUNIT_ASSERT(!b);

    // Quoted strings must not be coerced to bool/number/null.
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":"true"})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= s);
    CPPUNIT_ASSERT_EQUAL(u"true"_ustr, s);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":"false"})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= s);
    CPPUNIT_ASSERT_EQUAL(u"false"_ustr, s);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":"42"})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= s);
    CPPUNIT_ASSERT_EQUAL(u"42"_ustr, s);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":"null"})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= s);
    CPPUNIT_ASSERT_EQUAL(u"null"_ustr, s);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":"\uD83D\uDE00"})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= s);
    CPPUNIT_ASSERT_EQUAL(OUString::fromUtf8("\xF0\x9F\x98\x80"), s);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":42})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= f);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(42.0, f, 1e-12);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":null})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= s);
    CPPUNIT_ASSERT(s.isEmpty());

    // Empty and zero-column results show an empty cell, like null.
    for (const char* pEmpty : { R"({"id":"1","status":"ok","result":[]})",
                                R"({"id":"1","status":"ok","result":[[]]})" })
    {
        s = u"x"_ustr;
        CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(pEmpty, aOut, sErr));
        CPPUNIT_ASSERT(aOut >>= s);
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
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(aTwoEmptyRows, aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= s);
    CPPUNIT_ASSERT(s.isEmpty());

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":[1,2,3]})", aOut, sErr));
    // A numeric list should produce a 1×N grid.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMatrix;
    CPPUNIT_ASSERT(aOut >>= aMatrix);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aMatrix.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aMatrix[0].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, gridNumber(aMatrix, 0, 0), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.0, gridNumber(aMatrix, 0, 2), 1e-12);

    // Rectangular nested numeric lists should produce an R×C grid.
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":[[1,2],[3,4]]})", aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
    CPPUNIT_ASSERT(aOut >>= aGrid);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aGrid.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aGrid[0].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aGrid[1].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, gridNumber(aGrid, 0, 0), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, gridNumber(aGrid, 0, 1), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.0, gridNumber(aGrid, 1, 0), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(4.0, gridNumber(aGrid, 1, 1), 1e-12);

    // Mixed grid keeps strings.
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":[[1,"a"],[2,"b"]]})", aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMixed;
    CPPUNIT_ASSERT(aOut >>= aMixed);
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
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":[[1],[2],[3]]})", aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aCol;
    CPPUNIT_ASSERT(aOut >>= aCol);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aCol.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aCol[0].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aCol[1].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aCol[2].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(1.0, gridNumber(aCol, 0, 0), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, gridNumber(aCol, 1, 0), 1e-12);
    CPPUNIT_ASSERT_DOUBLES_EQUAL(3.0, gridNumber(aCol, 2, 0), 1e-12);

    // Single-element list stays 1×1 matrix (not bare scalar) for stack consistency.
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":[5]})", aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aOne;
    CPPUNIT_ASSERT(aOut >>= aOne);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOne.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOne[0].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(5.0, gridNumber(aOne, 0, 0), 1e-12);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":["one"]})", aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aOneString;
    CPPUNIT_ASSERT(aOut >>= aOneString);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOneString.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOneString[0].getLength());
    CPPUNIT_ASSERT(aOneString[0][0] >>= s);
    CPPUNIT_ASSERT_EQUAL(u"one"_ustr, s);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":[true]})", aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aOneBool;
    CPPUNIT_ASSERT(aOut >>= aOneBool);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOneBool.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aOneBool[0].getLength());
    CPPUNIT_ASSERT(aOneBool[0][0] >>= b);
    CPPUNIT_ASSERT(b);

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":[["a"],["b"]]})", aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aStringCol;
    CPPUNIT_ASSERT(aOut >>= aStringCol);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aStringCol.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aStringCol[0].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aStringCol[1].getLength());

    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(R"({"id":"1","status":"ok","result":[[1,2],["a","b"]]})", aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMixedRows;
    CPPUNIT_ASSERT(aOut >>= aMixedRows);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aMixedRows.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aMixedRows[0].getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aMixedRows[1].getLength());

    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(R"({"id":"1","status":"ok","result":[[1,2],[3]]})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));

    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(R"({"id":"1","status":"ok","result":"\uD83D"})", aOut, sErr));
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(
        R"({"id":"1","status":"ok","result":1} trailing)", aOut, sErr));

    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(R"({"id":"1","status":"ok"})", aOut, sErr));
    CPPUNIT_ASSERT(aOut >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
}

CPPUNIT_TEST_FIXTURE(Test, test_anyJsonFragment_roundTrip)
{
    // Every kind fills aOut with a cell value; each case checks both the kind and the value.
    using co::pythoncompute::jsonResultToAny;

    auto wrapOk = [](const OUString& sFragment) {
        tools::JsonWriter aWriter;
        aWriter.put("id", "t");
        aWriter.put("status", "ok");
        aWriter.putRaw("\"result\": " + std::string(sFragment.toUtf8()));
        return aWriter.finishAndGetAsStdString();
    };

    cpo::uno::Any aOut;
    OUString sErr;

    // A row vector should serialize as a flat JSON array and parse back as a 1×N grid.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aRow{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(2.0),
                                           cpo::uno::Any(3.0) },
    };
    const OUString sRow = dataJson(cpo::uno::Any(aRow));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(wrapOk(sRow), aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aRowMat;
    CPPUNIT_ASSERT(aOut >>= aRowMat);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(1), aRowMat.getLength());
    CPPUNIT_ASSERT_EQUAL(sal_Int32(3), aRowMat[0].getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(2.0, gridNumber(aRowMat, 0, 1), 1e-12);

    // Typed double 2×2 stays nested through emit → parse.
    cpo::uno::Sequence<cpo::uno::Sequence<double>> aDGrid{
        cpo::uno::Sequence<double>{ 1.0, 2.0 },
        cpo::uno::Sequence<double>{ 3.0, 4.0 },
    };
    const OUString sGrid = dataJson(cpo::uno::Any(aDGrid));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(wrapOk(sGrid), aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aParsedGrid;
    CPPUNIT_ASSERT(aOut >>= aParsedGrid);
    CPPUNIT_ASSERT_EQUAL(sal_Int32(2), aParsedGrid.getLength());
    CPPUNIT_ASSERT_DOUBLES_EQUAL(4.0, gridNumber(aParsedGrid, 1, 1), 1e-12);

    // Mixed grid keeps string cells.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMixed{
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(1.0), cpo::uno::Any(u"a"_ustr) },
        cpo::uno::Sequence<cpo::uno::Any>{ cpo::uno::Any(2.0), cpo::uno::Any(u"b"_ustr) },
    };
    const OUString sMixed = dataJson(cpo::uno::Any(aMixed));
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(wrapOk(sMixed), aOut, sErr));
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aMixedOut;
    CPPUNIT_ASSERT(aOut >>= aMixedOut);
    OUString s01;
    CPPUNIT_ASSERT(aMixedOut[0][1] >>= s01);
    CPPUNIT_ASSERT_EQUAL(u"a"_ustr, s01);

    // Quoted numeric string stays a string through the envelope.
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, jsonResultToAny(okReply(u"t"_ustr, u"42"_ustr), aOut, sErr));
    OUString sQuoted;
    CPPUNIT_ASSERT(aOut >>= sQuoted);
    CPPUNIT_ASSERT_EQUAL(u"42"_ustr, sQuoted);
}

// Reply values, id, and error classification

// Parsing a reply should extract both the request id and a mixed row of values in one pass.
CPPUNIT_TEST_FIXTURE(Test, test_replyResultValuesInOnePass)
{
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;
    OUString sId;

    CPPUNIT_ASSERT_EQUAL(
        ResultKind::Ok,
        jsonResultToAny(R"({"id":"py-1","images":[],"result":[[1.5,"a\u00e9",true,null]],)"
                        R"("status":"ok","stdout":""})",
                        aOut, sErr, &sId));
    CPPUNIT_ASSERT_EQUAL(u"py-1"_ustr, sId);

    // Null in the mixed row should map to an empty string alongside the scalar values.
    cpo::uno::Sequence<cpo::uno::Sequence<cpo::uno::Any>> aGrid;
    CPPUNIT_ASSERT(aOut >>= aGrid);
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
    cpo::uno::Any aOut;
    OUString sErr;
    OUString sId;

    jsonResultToAny(R"({"id":"py-1","status":"ok","result":1})", aOut, sErr, &sId);
    CPPUNIT_ASSERT_EQUAL(u"py-1"_ustr, sId);

    // Whitespace around keys should be ignored and string escapes decoded.
    jsonResultToAny(R"({ "id" : "a\"b\u00e9" })", aOut, sErr, &sId);
    CPPUNIT_ASSERT_EQUAL(u"a\"b\u00e9"_ustr, sId);

    // A pretty-printed reply should parse like a compact one.
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok,
                         jsonResultToAny("{\n\t\"id\" : \"py-2\" ,\r\n \"result\" : 2\n}\n", aOut,
                                         sErr, &sId));
    CPPUNIT_ASSERT_EQUAL(u"py-2"_ustr, sId);

    // A nested "id" should be ignored in favor of the top-level one.
    jsonResultToAny(R"({"x":{"id":"inner"},"id":"outer"})", aOut, sErr, &sId);
    CPPUNIT_ASSERT_EQUAL(u"outer"_ustr, sId);

    // Non-object bodies and missing, empty, non-string, or invalid UTF-8 ids should yield empty.
    for (const char* pJson : { R"({"x":{"id":"inner"}})", R"({"id":5})", R"({"id":""})",
                               R"({"id":null})", R"({"id":["py-1"]})", R"([{"id":"py-1"}])",
                               "[1,2]", "not json", "{\"id\":\"\xC0\x80\"}" })
    {
        sId = u"stale"_ustr;
        jsonResultToAny(pJson, aOut, sErr, &sId);
        CPPUNIT_ASSERT_MESSAGE(pJson, sId.isEmpty());
    }
}

// Error replies should be classified by their transient flag alone.
CPPUNIT_TEST_FIXTURE(Test, test_jsonErrorReplyKind)
{
    using co::pythoncompute::jsonResultToAny;

    cpo::uno::Any aOut;
    OUString sErr;

    // A user-code error should be deterministic and show #VALUE!.
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError,
                         jsonResultToAny(errorReply("1", "boom"), aOut, sErr));
    CPPUNIT_ASSERT_EQUAL(u"boom"_ustr, sErr);
    double fErr = 0.0;
    CPPUNIT_ASSERT(aOut >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));

    // A disabled reply marked transient should be retried like any transient error and show
    // #VALUE!.
    fErr = 0.0;
    aOut.clear();
    CPPUNIT_ASSERT_EQUAL(
        ResultKind::TransientError,
        jsonResultToAny(errorReply("1", "Python compute is disabled", true), aOut, sErr));
    CPPUNIT_ASSERT_EQUAL(u"Python compute is disabled"_ustr, sErr);
    CPPUNIT_ASSERT(aOut >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));

    // Any other error marked transient should be retried and show #VALUE!.
    fErr = 0.0;
    aOut.clear();
    CPPUNIT_ASSERT_EQUAL(ResultKind::TransientError,
                         jsonResultToAny(errorReply("1", "Request timeout", true), aOut, sErr));
    CPPUNIT_ASSERT_EQUAL(u"Request timeout"_ustr, sErr);
    CPPUNIT_ASSERT(aOut >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
}

// Error cases: reply id recovery

// A reply that fails mid-parse should still return any id read before the error.
CPPUNIT_TEST_FIXTURE(Test, test_replyIdKeptWhenParseStops)
{
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;
    OUString sId;

    // Truncated body.
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError,
                         jsonResultToAny("{\"id\":\"py-1\"", aOut, sErr, &sId));
    CPPUNIT_ASSERT_EQUAL(u"py-1"_ustr, sId);

    // Nest the result past the parser's own depth limit, stopping the parse after an escaped id.
    std::string sDeep = R"({"id":"a\"b","result":)" + std::string(100000, '[');
    sDeep += std::string(100000, ']') + "}";
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(sDeep, aOut, sErr, &sId));
    CPPUNIT_ASSERT_EQUAL(u"a\"b"_ustr, sId);
}

// An over-nested member before "id" should reject the reply while still extracting the id.
CPPUNIT_TEST_FIXTURE(Test, test_replyIdKeptAfterDeepMemberBeforeIt)
{
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;
    OUString sId;

    // Nest past our depth limit but within the parser's, which keeps reading up to "id".
    const std::string sJson = R"({"data":)" + std::string(100, '[') + std::string(100, ']')
                              + R"(,"id":"py-1","result":1})";
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(sJson, aOut, sErr, &sId));
    CPPUNIT_ASSERT_EQUAL(u"py-1"_ustr, sId);
}

// A reply with a wrong-typed member before "id" should still finish its pending cell as #VALUE!
// rather than leaving it #BUSY!.
CPPUNIT_TEST_FIXTURE(Test, test_completeFinishesWhenIdFollowsBadMember)
{
    uno::Reference<sheet::XVolatileResult> xVol;
    CPPUNIT_ASSERT(mxPy->getPy(cellA1(), u"result=sorted"_ustr, {}) >>= xVol);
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
    cpo::uno::Any aOut;
    OUString sErr;

    for (const char* pMember :
         { R"("status":1)", R"("status":null)", R"("error":5)", R"("error":null)",
           R"("transient":"yes")", R"("transient":null)", R"("images":"a")", R"("images":{})",
           R"("images":null)" })
    {
        const std::string sJson = std::string(R"({"id":"1","result":1,)") + pMember + "}";
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pMember, ResultKind::ServiceError,
                                     jsonResultToAny(sJson, aOut, sErr));
        double fErr = 0;
        CPPUNIT_ASSERT(aOut >>= fErr);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
    }

    // The same members with their expected types should keep the result.
    CPPUNIT_ASSERT_EQUAL(
        ResultKind::Ok,
        jsonResultToAny(
            R"({"id":"1","result":1,"status":"ok","error":"","transient":false,"images":[]})",
            aOut, sErr));
    double f = 0;
    CPPUNIT_ASSERT(aOut >>= f);
    CPPUNIT_ASSERT_EQUAL(1.0, f);
}

// An error reply with empty or missing error text should fill in a fallback message and show
// #VALUE!.
CPPUNIT_TEST_FIXTURE(Test, test_replyEmptyErrorText)
{
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;

    for (const char* pJson :
         { R"({"id":"1","status":"error","error":""})", R"({"id":"1","status":"error"})" })
    {
        CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(pJson, aOut, sErr));
        CPPUNIT_ASSERT(!sErr.isEmpty());
        double fErr = 0;
        CPPUNIT_ASSERT(aOut >>= fErr);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
    }

    // Empty error text should still honor the transient flag.
    CPPUNIT_ASSERT_EQUAL(ResultKind::TransientError,
                         jsonResultToAny(errorReply("1", "", true), aOut, sErr));
    CPPUNIT_ASSERT(!sErr.isEmpty());
    double fTransient = 0;
    CPPUNIT_ASSERT(aOut >>= fTransient);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fTransient));
}

// Error cases: invalid result shapes

// A JSON object anywhere inside the result should be rejected.
CPPUNIT_TEST_FIXTURE(Test, test_replyObjectInResult)
{
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;

    for (const char* pResult : { R"({"a":1})", R"([1,{"a":1}])", R"([[{}]])" })
    {
        const std::string sJson = std::string(R"({"id":"1","result":)") + pResult + "}";
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pResult, ResultKind::ServiceError,
                                     jsonResultToAny(sJson, aOut, sErr));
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
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok,
                         jsonResultToAny(aWriter.finishAndGetAsStdString(), aOut, sErr));
    double f = 0;
    CPPUNIT_ASSERT(aOut >>= f);
    CPPUNIT_ASSERT_EQUAL(1.0, f);
}

// A mixed list like [1, [2]] with a scalar followed by a row should be rejected.
CPPUNIT_TEST_FIXTURE(Test, test_jsonScalarThenListIsServiceError)
{
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;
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
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aJson, aOut, sErr));
}

// A mixed list like [[1], 2] with a row followed by a scalar should be rejected.
CPPUNIT_TEST_FIXTURE(Test, test_jsonListThenScalarIsServiceError)
{
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;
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
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aJson, aOut, sErr));
}

// A result nested deeper than a list of lists should be rejected.
CPPUNIT_TEST_FIXTURE(Test, test_jsonThreeLevelColumnIsServiceError)
{
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;
    const std::string aJson = okReplyWith([](tools::JsonWriter& rWriter) {
        auto aOuter = rWriter.startAnonArray();
        for (int n : { 1, 2 })
        {
            auto aRow = rWriter.startAnonArray();
            rWriter.putSimpleValue(n);
        }
    });
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aJson, aOut, sErr));

    // Shapes that flatten to a 1×1 matrix, a 3×1 column, or an empty cell should also fail.
    for (const char* pResult : { "[[[1]]]", "[[1],[2],[[3]]]", "[[[]]]" })
    {
        const std::string sJson
            = std::string(R"({"id":"1","status":"ok","result":)") + pResult + "}";
        CPPUNIT_ASSERT_EQUAL_MESSAGE(pResult, ResultKind::ServiceError,
                                     jsonResultToAny(sJson, aOut, sErr));
        double fErr = 0;
        CPPUNIT_ASSERT(aOut >>= fErr);
        CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
    }
}

// A ragged list mixing empty and non-empty rows should be rejected in either order.
CPPUNIT_TEST_FIXTURE(Test, test_jsonEmptyRowBesideRowIsServiceError)
{
    using co::pythoncompute::jsonResultToAny;
    cpo::uno::Any aOut;
    OUString sErr;
    // Non-empty row followed by an empty row: [[1, 2], []].
    const std::string aRowThenEmpty = okReplyWith([](tools::JsonWriter& rWriter) {
        {
            auto aRow = rWriter.startAnonArray();
            rWriter.putSimpleValue(1);
            rWriter.putSimpleValue(2);
        }
        auto aEmpty = rWriter.startAnonArray();
    });
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aRowThenEmpty, aOut, sErr));

    // Empty row followed by a non-empty row: [[], [1]].
    const std::string aEmptyThenRow = okReplyWith([](tools::JsonWriter& rWriter) {
        {
            auto aEmpty = rWriter.startAnonArray();
        }
        auto aRow = rWriter.startAnonArray();
        rWriter.putSimpleValue(1);
    });
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, jsonResultToAny(aEmptyThenRow, aOut, sErr));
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
    cpo::uno::Any aOut;
    OUString sErr;
    CPPUNIT_ASSERT_EQUAL_MESSAGE(sMessage, ResultKind::ImageRefused,
                                 co::pythoncompute::jsonResultToAny(sReply, aOut, sErr));
    double fErr = 0;
    CPPUNIT_ASSERT_MESSAGE(sMessage, aOut >>= fErr);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(sMessage, FormulaError::NoValue, GetDoubleErrorValue(fErr));
}

// Image results
// An ok reply with one image should decode to a bitmap graphic of the expected size.
CPPUNIT_TEST_FIXTURE(Test, test_imageResultIsGraphic)
{
    cpo::uno::Any aOut;
    OUString sErr;
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok,
                         co::pythoncompute::jsonResultToAny(imageReply({ kPngTallB64 }), aOut,
                                                            sErr));

    const Graphic aGraphic = graphicOf(aOut);
    CPPUNIT_ASSERT_EQUAL(GraphicType::Bitmap, aGraphic.GetType());
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), aGraphic.GetSizePixel());
}

// A reply with both an image and a result value should return the image.
CPPUNIT_TEST_FIXTURE(Test, test_imageWinsOverResult)
{
    cpo::uno::Any aOut;
    OUString sErr;
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok,
                         co::pythoncompute::jsonResultToAny(imageReply({ kPngTallB64 }, 7.0),
                                                            aOut, sErr));
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), graphicOf(aOut).GetSizePixel());
}

// A reply with several images should return only the first image.
CPPUNIT_TEST_FIXTURE(Test, test_imageFirstOfSeveral)
{
    cpo::uno::Any aOut;
    OUString sErr;
    CPPUNIT_ASSERT_EQUAL(
        ResultKind::Ok,
        co::pythoncompute::jsonResultToAny(imageReply({ kPngWideB64, kPngTallB64 }), aOut, sErr));

    // 10x1 is the first image, 1x2 is the second.
    CPPUNIT_ASSERT_EQUAL(Size(10, 1), graphicOf(aOut).GetSizePixel());
}

// An empty images array with a null result should produce an empty cell.
CPPUNIT_TEST_FIXTURE(Test, test_imageEmptyArrayIsNoImage)
{
    cpo::uno::Any aOut;
    OUString sErr;
    tools::JsonWriter aWriter;
    aWriter.put("id", "1");
    aWriter.put("status", "ok");
    aWriter.putNull("result");
    {
        auto aArray = aWriter.startArray("images");
    }
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, co::pythoncompute::jsonResultToAny(
                                             aWriter.finishAndGetAsStdString(), aOut, sErr));
    CPPUNIT_ASSERT_EQUAL(OUString(), aOut.get<OUString>());
}

// A top-down BMP with a negative header height should decode normally.
CPPUNIT_TEST_FIXTURE(Test, test_imageTopDownBmp)
{
    cpo::uno::Any aOut;
    OUString sErr;
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, co::pythoncompute::jsonResultToAny(
                                             imageReply({ topDownBmp(2, 3) }), aOut, sErr));
    CPPUNIT_ASSERT_EQUAL(Size(2, 3), graphicOf(aOut).GetSizePixel());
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
    cpo::uno::Any aOut;
    OUString sErr;
    CPPUNIT_ASSERT_EQUAL(ResultKind::ServiceError, co::pythoncompute::jsonResultToAny(
                                                       aWriter.finishAndGetAsStdString(), aOut,
                                                       sErr));
    CPPUNIT_ASSERT_EQUAL(u"boom"_ustr, sErr);
    double fErr = 0;
    CPPUNIT_ASSERT(aOut >>= fErr);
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
        cpo::uno::Any aOut;
        OUString sErr;
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            pTail, ResultKind::ServiceError,
            co::pythoncompute::jsonResultToAny(withTail(pTail), aOut, sErr));
        double fErr = 0;
        CPPUNIT_ASSERT_MESSAGE(pTail, aOut >>= fErr);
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
    cpo::uno::Any aOut;
    OUString sErr;
    CPPUNIT_ASSERT_EQUAL(ResultKind::Ok, co::pythoncompute::jsonResultToAny(
                                             imageReply({ blackPng(4096, 4096) }), aOut, sErr));
    CPPUNIT_ASSERT_EQUAL(Size(4096, 4096), graphicOf(aOut).GetSizePixel());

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
    cpo::uno::Any aOut;
    OUString sErr;
    CPPUNIT_ASSERT_EQUAL(ResultKind::TransientError,
                         co::pythoncompute::jsonResultToAny(
                             imageReply({ std::string(nLimit + 1, 'A') }), aOut, sErr));
    double fErr = 0;
    CPPUNIT_ASSERT(aOut >>= fErr);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, GetDoubleErrorValue(fErr));
}

}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
