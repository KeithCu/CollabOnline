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

// Calc with the =PY() add-in. Module_sc.mk builds this test only with Python compute on Linux.

#include "helper/qahelper.hxx"

#include <docfunc.hxx>
#include <document.hxx>
#include <formulacell.hxx>
#include <markdata.hxx>
#include <undomanager.hxx>

#include <bridge.h>
#include <formula/errorcodes.hxx>
#include <tools/json_writer.hxx>
#include <vcl/graph.hxx>
#include <vcl/scheduler.hxx>
#include <vcl/svapp.hxx>

#include <memory>
#include <stdlib.h>
#include <string>
#include <string_view>
#include <vector>

class PythonComputeTest : public ScUcalcTestBase
{
};

namespace
{
int countRequest(void* pUserData, const pythoncompute_request* pRequest)
{
    // The kit's callback writes a socket: never under Solar. (An assert would be swallowed
    // by take_requests; refusing makes the emit count fail instead.)
    if (Application::GetSolarMutex().IsCurrentThread())
        return 0;
    auto* pId = static_cast<std::string*>(pUserData);
    pId->assign(pRequest->id, pRequest->idLen);
    return 1;
}

// Take queued requests as the kit does, storing the last id in rLast and returning the count.
int takeRequests(std::string& rLast)
{
    SolarMutexReleaser aReleaser; // take_requests must run without Solar
    return pythoncompute_take_requests(countRequest, &rLast);
}

struct QueuedRequest
{
    std::string id;
    std::string code;
};

int collectRequests(void* pUserData, const pythoncompute_request* pRequest)
{
    if (Application::GetSolarMutex().IsCurrentThread())
        return 0;
    auto* pOut = static_cast<std::vector<QueuedRequest>*>(pUserData);
    pOut->push_back(QueuedRequest{ std::string(pRequest->id, pRequest->idLen),
                                   std::string(pRequest->code, pRequest->codeLen) });
    return 1;
}

// Take all queued requests as the kit does.
std::vector<QueuedRequest> takeAllRequests()
{
    std::vector<QueuedRequest> aReqs;
    SolarMutexReleaser aReleaser;
    pythoncompute_take_requests(collectRequests, &aReqs);
    return aReqs;
}

/// Takes the one queued request and returns its id. Fails if not exactly one is queued.
std::string takeOneRequestId()
{
    std::string aId;
    CPPUNIT_ASSERT_EQUAL(1, takeRequests(aId));
    return aId;
}

/// Hands rReply to the add-in, as the kit does with a result from coolwsd.
void complete(const OString& rReply)
{
    SolarMutexReleaser aReleaser; // complete takes Solar itself
    CPPUNIT_ASSERT_EQUAL(1, pythoncompute_complete(rReply.getStr(), rReply.getLength()));
}

// Answer request sId with fResult as an ok result.
void completeOkId(std::string_view sId, double fResult)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", sId);
    aWriter.put("status", "ok");
    aWriter.put("result", fResult);
    complete(aWriter.finishAndGetAsOString());
}

// Take the one queued request and answer it with fResult as an ok result.
void completeOk(double fResult) { completeOkId(takeOneRequestId(), fResult); }

/// Takes the one queued request and answers it with the text sResult as an ok result.
void completeOk(std::string_view sResult)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", takeOneRequestId());
    aWriter.put("status", "ok");
    aWriter.put("result", sResult);
    complete(aWriter.finishAndGetAsOString());
}

// The AddIn only queues requests when the Online kit brokers them (kit/Kit.cpp).
struct KitBrokers
{
    KitBrokers() { setenv("COOL_PYTHON_COMPUTE", "1", 1); }
    ~KitBrokers() { unsetenv("COOL_PYTHON_COMPUTE"); }
};

struct ResetAddIn
{
    ~ResetAddIn() { pythoncompute_reset_for_tests(); } // also if an assert fails
};
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorNoStorm)
{
    // A real cell and Calc's own ScAddInListener. After an error result, recalcs and
    // scheduler idle inside the retry window send no new request.
    KitBrokers aKitBrokers;

    // Enter a =PY() cell and interpret it.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")"_ustr);
    m_pDoc->CalcAll();

    ResetAddIn aReset;

    // Take the queued requests, as the kit does.
    std::string aId;
    int nEmits = takeRequests(aId);
    // CalcAll interpreted A1 once; its one =PY() call queued one request.
    CPPUNIT_ASSERT_EQUAL(1, nEmits);
    CPPUNIT_ASSERT(aId.starts_with("py-"));

    // Answer with a transient error, as coolwsd does for its own errors (transport, timeout).
    tools::JsonWriter aWriter;
    aWriter.put("id", aId);
    aWriter.put("status", "error");
    aWriter.put("error", "boom");
    aWriter.put("transient", true);
    complete(aWriter.finishAndGetAsOString());

    // Recalculate many times inside the retry window (seconds; this loop takes milliseconds).
    for (int i = 0; i < 20; ++i)
    {
        Scheduler::ProcessEventsToIdle();
        m_pDoc->CalcAll();
        nEmits += takeRequests(aId);
    }
    // Still 1: a transient error is cached, and the same code is not sent again until the retry
    // window (kRetryAfterMs in bridge.cxx) is over. Each CalcAll interpreted A1, but getPy()
    // returned the cached result, which holds #VALUE!, without queuing a request.
    CPPUNIT_ASSERT_EQUAL(1, nEmits);
    // A service error shows as #VALUE! (anyjson.cxx jsonResultToAny).
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA1));

    // Control: once the window is over, the next CalcAll sends the request again.
    pythoncompute_set_retry_ms_for_tests(0);
    m_pDoc->CalcAll();
    nEmits += takeRequests(aId);
    CPPUNIT_ASSERT_EQUAL(2, nEmits);

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeBusy)
{
    // A =PY() cell that waits for its result has the Busy error, shown as #BUSY!. A finished
    // result that is the text #BUSY! is that text. A formula that uses a waiting cell is Busy,
    // and so is a LAMBDA body that calls =PY().
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // Enter a =PY() cell whose result is the text #BUSY!, and a formula that uses it.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result='#BUSY!'\")"_ustr);
    m_pDoc->SetString(aB1, u"=A1+1"_ustr);
    m_pDoc->CalcAll();

    // A1 has sent its request and waits: it has the Busy error, and so does B1.
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aB1));

    {
        // A clone of a Busy cell is Busy. Only the original listens for the result, so a clone
        // is dirty, except in a clipboard document.
        const ScFormulaCell* pOriginal = m_pDoc->GetFormulaCell(aA1);
        CPPUNIT_ASSERT(pOriginal);
        CPPUNIT_ASSERT(!pOriginal->GetDirty());
        std::unique_ptr<ScFormulaCell> pClone(pOriginal->Clone());
        CPPUNIT_ASSERT(pClone->GetDirty());
        ScDocument aClipDoc(SCDOCMODE_CLIP);
        ScFormulaCell aClipClone(*pOriginal, aClipDoc, aA1);
        CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, aClipClone.GetErrCode());
        CPPUNIT_ASSERT(!aClipClone.GetDirty());
    }

    // Answer A1's request with the text #BUSY!. A1 shows the same text, but now as a string
    // with no error.
    completeOk("#BUSY!");
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aA1));

    // Enter a LAMBDA whose body calls =PY(). The cell is Busy until the result comes.
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA2, u"=LAMBDA(a; PY(\"result=2\"))(1)"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA2));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA2));

    // Answer the request. The cell gets the value.
    completeOk(2);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aA2));
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aA2));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeBusyTwoCalls)
{
    // Busy ends the interpretation of a formula like any error: the second =PY() call of a
    // formula sends its request once the first call has its result.
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // Enter a formula with two =PY() calls. The first call is Busy, so the cell is Busy.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")+PY(\"result=2\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));

    // Answer the first call, the only request queued. Now the second call is Busy.
    completeOk(1);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));

    // Answer the second call. The cell gets the sum.
    completeOk(2);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(aA1));

    // Recalculating again should keep both cached calls in A1 without resending.
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(size_t(0), takeAllRequests().size());

    // Two identical calls in one cell should share one request.
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA2, u"=PY(\"result=5\")+PY(\"result=5\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA2));
    completeOk(5);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(10.0, m_pDoc->GetValue(aA2));
    CPPUNIT_ASSERT_EQUAL(size_t(0), takeAllRequests().size());

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeBusyDependents)
{
    // A Busy cell is Busy in every formula that uses it: through a single reference, a range, a
    // chain, and from another sheet. When its result comes, each of them is dirty and gets its
    // value with no full recalculation.
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // A2 is a =PY() cell between two values. The formulas in row 1 and on sheet Other use it.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    m_pDoc->InsertTab(1, u"Other"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    const ScAddress aA3(0, 2, 0);
    const ScAddress aB1(1, 0, 0);
    const ScAddress aC1(2, 0, 0);
    const ScAddress aD1(3, 0, 0);
    const ScAddress aOtherA1(0, 0, 1);
    m_pDoc->SetValue(aA1, 1.0);
    m_pDoc->SetString(aA2, u"=PY(\"result=2\")"_ustr);
    m_pDoc->SetValue(aA3, 3.0);
    m_pDoc->SetString(aB1, u"=A2+1"_ustr);
    m_pDoc->SetString(aC1, u"=SUM(A1:A3)"_ustr);
    m_pDoc->SetString(aD1, u"=C1*2"_ustr);
    m_pDoc->SetString(aOtherA1, u"=SUM($Py.A1:A3)"_ustr);
    m_pDoc->CalcAll();

    // A2 waits for its result, and every formula that uses it is Busy.
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA2));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aC1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aD1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aOtherA1));

    // Answer A2's request.
    completeOk(2);

    // No CalcAll: the result marks the dependents dirty, and reading a cell interprets it.
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aA2));
    CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(aB1));
    CPPUNIT_ASSERT_EQUAL(6.0, m_pDoc->GetValue(aC1));
    CPPUNIT_ASSERT_EQUAL(12.0, m_pDoc->GetValue(aD1));
    CPPUNIT_ASSERT_EQUAL(6.0, m_pDoc->GetValue(aOtherA1));

    m_pDoc->DeleteTab(1);
    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeBusyRangeArg)
{
    // A =PY() call whose range argument holds a Busy cell is Busy and sends no request. Once
    // that cell has its result, the call sends its request.
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // A2 is a =PY() cell between two values. B1 passes A1:A3 to another =PY() call.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    const ScAddress aA3(0, 2, 0);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetValue(aA1, 1.0);
    m_pDoc->SetString(aA2, u"=PY(\"result=2\")"_ustr);
    m_pDoc->SetValue(aA3, 3.0);
    m_pDoc->SetString(aB1, u"=PY(\"result=sum(data)\";A1:A3)"_ustr);
    m_pDoc->CalcAll();

    // The range holds the Busy A2, so B1 is Busy too.
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA2));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aB1));

    // Answer A2's request. completeOk() fails unless exactly one request is queued, so B1 has
    // sent none.
    completeOk(2);
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aA2));

    // Reading B1 interprets it. The range is complete now, so B1 sends its request and waits.
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aB1));

    // Answer B1's request. B1 gets the value.
    completeOk(6);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(6.0, m_pDoc->GetValue(aB1));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorRangeArg)
{
    // A range argument that holds an error other than Busy is still Err:504, and the add-in is
    // not called.
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // A1:A2 holds a value and #N/A. B1 passes A1:A2 to a =PY() call.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetValue(ScAddress(0, 0, 0), 1.0);
    m_pDoc->SetString(ScAddress(0, 1, 0), u"=NA()"_ustr);
    m_pDoc->SetString(aB1, u"=PY(\"result=1\";A1:A2)"_ustr);
    m_pDoc->CalcAll();

    // B1 is Err:504, not Busy, and no request is queued.
    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalParameter, m_pDoc->GetErrCode(aB1));
    std::string aLast;
    CPPUNIT_ASSERT_EQUAL(0, takeRequests(aLast));

    m_pDoc->DeleteTab(0);
}

// SUM over a =PY() call returning a numeric list should add every element, not only the first.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeListInSum)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // Enter a formula that sums a =PY() call.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=SUM(PY(\"result=[2,3]\"))"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));

    // Answer the request with [2, 3].
    tools::JsonWriter aWriter;
    aWriter.put("id", takeOneRequestId());
    aWriter.put("status", "ok");
    {
        auto aResult = aWriter.startArray("result");
        aWriter.putSimpleValue(2);
        aWriter.putSimpleValue(3);
    }
    complete(aWriter.finishAndGetAsOString());
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();

    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT_EQUAL(5.0, m_pDoc->GetValue(aA1));

    m_pDoc->DeleteTab(0);
}

// Cell position cache key and hard recalc

// Two cells with identical =PY() formulas should get separate requests and results.
// Shifting them to new cells should miss the cache and send fresh requests.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeCellPositionCacheKey)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA1, u"=PY(\"import random; result=random.random()\")"_ustr);
    m_pDoc->SetString(aA2, u"=PY(\"import random; result=random.random()\")"_ustr);
    m_pDoc->CalcAll();

    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA2));

    const std::vector<QueuedRequest> aReqs = takeAllRequests();
    CPPUNIT_ASSERT_EQUAL(size_t(2), aReqs.size());
    CPPUNIT_ASSERT(aReqs[0].id != aReqs[1].id);

    // Recalculation walks column A top to bottom: A1 first, then A2.
    completeOkId(aReqs[0].id, 11.0);
    completeOkId(aReqs[1].id, 22.0);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();

    CPPUNIT_ASSERT_EQUAL(11.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(22.0, m_pDoc->GetValue(aA2));

    // Normal recalculation should keep both cached results.
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(size_t(0), takeAllRequests().size());
    CPPUNIT_ASSERT_EQUAL(11.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(22.0, m_pDoc->GetValue(aA2));

    // Insert column A to shift the formulas to B1 and B2.
    CPPUNIT_ASSERT(m_pDoc->InsertCol(ScRange(0, 0, 0, 0, m_pDoc->MaxRow(), 0)));
    m_pDoc->CalcAll();
    const ScAddress aB1(1, 0, 0);
    const ScAddress aB2(1, 1, 0);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aB2));

    const std::vector<QueuedRequest> aMovedReqs = takeAllRequests();
    CPPUNIT_ASSERT_EQUAL(size_t(2), aMovedReqs.size());
    // B1 first, then B2.
    completeOkId(aMovedReqs[0].id, 33.0);
    completeOkId(aMovedReqs[1].id, 44.0);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();

    CPPUNIT_ASSERT_EQUAL(33.0, m_pDoc->GetValue(aB1));
    CPPUNIT_ASSERT_EQUAL(44.0, m_pDoc->GetValue(aB2));

    m_pDoc->DeleteTab(0);
}

// Hard recalculating one sheet should rerun only that sheet's =PY() cells.
// Full hard recalculation should rerun all sheets, while normal recalculation keeps cache hits.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeHardRecalc)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Sheet1"_ustr);
    m_pDoc->InsertTab(1, u"Sheet2"_ustr);
    const ScAddress aSheet1A1(0, 0, 0);
    const ScAddress aSheet2A1(0, 0, 1);
    m_pDoc->SetString(aSheet1A1, u"=PY(\"result=s1\")"_ustr);
    m_pDoc->SetString(aSheet2A1, u"=PY(\"result=s2\")"_ustr);
    m_pDoc->CalcAll();

    const std::vector<QueuedRequest> aInitReqs = takeAllRequests();
    CPPUNIT_ASSERT_EQUAL(size_t(2), aInitReqs.size());
    for (const QueuedRequest& rReq : aInitReqs)
        completeOkId(rReq.id, rReq.code == "result=s1" ? 10.0 : 20.0);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(10.0, m_pDoc->GetValue(aSheet1A1));
    CPPUNIT_ASSERT_EQUAL(20.0, m_pDoc->GetValue(aSheet2A1));

    // Normal recalculation should keep both cached results.
    m_pDoc->CalcAll();
    m_xDocShell->DoRecalc(false);
    CPPUNIT_ASSERT_EQUAL(size_t(0), takeAllRequests().size());
    CPPUNIT_ASSERT_EQUAL(10.0, m_pDoc->GetValue(aSheet1A1));
    CPPUNIT_ASSERT_EQUAL(20.0, m_pDoc->GetValue(aSheet2A1));

    // Hard-recalculating Sheet2 should rerun only Sheet2.A1.
    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalcSheet(1).has_value());
    const std::vector<QueuedRequest> aSheet2Reqs = takeAllRequests();
    CPPUNIT_ASSERT_EQUAL(size_t(1), aSheet2Reqs.size());
    CPPUNIT_ASSERT_EQUAL(std::string("result=s2"), aSheet2Reqs[0].code);

    Scheduler::ProcessEventsToIdle();
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aSheet2A1));
    CPPUNIT_ASSERT_EQUAL(10.0, m_pDoc->GetValue(aSheet1A1));
    // A follow-up recalculation should still keep Sheet1.A1 cached.
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(size_t(0), takeAllRequests().size());

    completeOkId(aSheet2Reqs[0].id, 25.0);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(10.0, m_pDoc->GetValue(aSheet1A1));
    CPPUNIT_ASSERT_EQUAL(25.0, m_pDoc->GetValue(aSheet2A1));

    // Full hard recalculation should rerun both sheets.
    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalc().has_value());
    const std::vector<QueuedRequest> aAllReqs = takeAllRequests();
    CPPUNIT_ASSERT_EQUAL(size_t(2), aAllReqs.size());
    Scheduler::ProcessEventsToIdle();
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aSheet1A1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aSheet2A1));

    for (const QueuedRequest& rReq : aAllReqs)
        completeOkId(rReq.id, rReq.code == "result=s1" ? 100.0 : 200.0);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(100.0, m_pDoc->GetValue(aSheet1A1));
    CPPUNIT_ASSERT_EQUAL(200.0, m_pDoc->GetValue(aSheet2A1));

    m_pDoc->DeleteTab(1);
    m_pDoc->DeleteTab(0);
}

// Hard recalculation while a =PY() request is in flight should not send a duplicate.
// Once the first reply arrives, the cell should rerun and take the fresh result.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeHardRecalcWhilePending)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")"_ustr);
    m_pDoc->CalcAll();
    const std::string aFirstId = takeOneRequestId();
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));

    // Hard recalculation while waiting should queue no extra request.
    CPPUNIT_ASSERT(m_xDocShell->DoHardRecalc().has_value());
    CPPUNIT_ASSERT_EQUAL(size_t(0), takeAllRequests().size());

    // Complete the first request. Recalculating should then queue the rerun.
    completeOkId(aFirstId, 1.0);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    const std::string aSecondId = takeOneRequestId();
    CPPUNIT_ASSERT(aFirstId != aSecondId);
    Scheduler::ProcessEventsToIdle();
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));

    completeOkId(aSecondId, 2.0);
    Scheduler::ProcessEventsToIdle();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(size_t(0), takeAllRequests().size());

    m_pDoc->DeleteTab(0);
}

namespace
{
// 10x1 and 1x2 PNG images with distinct dimensions.
constexpr std::string_view kPngWideB64
    = "iVBORw0KGgoAAAANSUhEUgAAAAoAAAABCAIAAABol6gpAAAA"
      "DUlEQVR42mNgaGDAgwBNnwUB+nIJ0wAAAABJRU5ErkJggg==";
constexpr std::string_view kPngTallB64
    = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAACCAIAAAAW4yFwAAAAEE"
      "lEQVR4nGNgaGBgYGhgAAAECAEBg8CJQQAAAABJRU5ErkJggg==";

// Answer the queued request with an ok reply carrying the base64 image aImage.
void completeImage(std::string_view aImage)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", takeOneRequestId());
    aWriter.put("status", "ok");
    {
        auto aImages = aWriter.startArray("images");
        auto aEntry = aWriter.startStruct();
        aWriter.put("format", "png");
        aWriter.put("data_b64", aImage);
    }
    complete(aWriter.finishAndGetAsOString());
}

// Get the pixel size of the image at rPos, or an empty size if there is none.
Size imageSizeAt(ScDocument& rDoc, const ScAddress& rPos)
{
    ScFormulaCell* pCell = rDoc.GetFormulaCell(rPos);
    const Graphic* pGraphic = pCell ? pCell->GetGraphic() : nullptr;
    return pGraphic ? pGraphic->GetSizePixel() : Size();
}

// Enter a =PY() formula at rPos and deliver the 1x2 image.
void enterImageCell(ScDocument& rDoc, const ScAddress& rPos)
{
    rDoc.SetString(rPos, u"=PY(\"plot\")"_ustr);
    rDoc.CalcAll();
    completeImage(kPngTallB64);
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(rDoc, rPos));
}
}

// Image results and caching
// A =PY() cell should show #BUSY! while pending and then display the returned image
// with empty cell text.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageResult)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"plot\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA1)->GetCellResultType() != formula::svImage);

    // No recalculation: the reply itself should make A1 dirty.
    completeImage(kPngTallB64);
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA1)->GetCellResultType() == formula::svImage);
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(*m_pDoc, aA1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT(m_pDoc->GetString(aA1).isEmpty());

    m_pDoc->DeleteTab(0);
}

// Recalculating an image cell should show #BUSY! without the old image until the new
// image arrives.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageBusyWhileRecalculating)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // Deliver the first image for B1 = 1.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetValue(aB1, 1.0);
    m_pDoc->SetString(aA1, u"=PY(\"plot\";B1)"_ustr);
    m_pDoc->CalcAll();
    completeImage(kPngTallB64);
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(*m_pDoc, aA1));

    // Changing B1 queues a new request and clears the old image while pending.
    m_pDoc->SetValue(aB1, 2.0);
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT_EQUAL(Size(), imageSizeAt(*m_pDoc, aA1));

    // Deliver the replacement image.
    completeImage(kPngWideB64);
    CPPUNIT_ASSERT_EQUAL(Size(10, 1), imageSizeAt(*m_pDoc, aA1));

    m_pDoc->DeleteTab(0);
}

// Reverting inputs to a cached image result should restore that image without a new
// request and mark the cell changed for repaint.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageCacheHit)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // Populate cached images for B1 = 1 and B1 = 2.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetValue(aB1, 1.0);
    m_pDoc->SetString(aA1, u"=PY(\"plot\";B1)"_ustr);
    m_pDoc->CalcAll();
    completeImage(kPngTallB64);
    m_pDoc->SetValue(aB1, 2.0);
    m_pDoc->CalcAll();
    completeImage(kPngWideB64);
    // Evaluate A1 to apply the 10x1 image before clearing the changed flag.
    CPPUNIT_ASSERT_EQUAL(Size(10, 1), imageSizeAt(*m_pDoc, aA1));

    // Clear the changed flag as a completed paint does.
    ScFormulaCell* pA1 = m_pDoc->GetFormulaCell(aA1);
    pA1->SetChanged(false);

    // Returning B1 to 1 should restore the first image and mark A1 changed.
    m_pDoc->SetValue(aB1, 1.0);
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(*m_pDoc, aA1));
    CPPUNIT_ASSERT(pA1->IsChanged());
    CPPUNIT_ASSERT(m_pDoc->GetString(aA1).isEmpty());
    std::string aLast;
    CPPUNIT_ASSERT_EQUAL(0, takeRequests(aLast));

    m_pDoc->DeleteTab(0);
}

// An IF formula should show the =PY() image on the taken branch and show the other
// branch's value without an image.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageInIfBranch)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetValue(aB1, 1.0);
    m_pDoc->SetString(aA1, u"=IF(B1=1;PY(\"plot\");7)"_ustr);
    m_pDoc->CalcAll();
    completeImage(kPngTallB64);
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA1)->GetCellResultType() == formula::svImage);

    // Switch to the non-image branch.
    m_pDoc->SetValue(aB1, 0.0);
    CPPUNIT_ASSERT_EQUAL(7.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA1)->GetCellResultType() != formula::svImage);

    m_pDoc->DeleteTab(0);
}

// Sheet operations and undo
// Filling an image formula across cells should give each copy its own request and image.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageFillRight)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    enterImageCell(*m_pDoc, aA1);

    // Fill A1 right to E1. A1 keeps its image.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectTable(0, true);
    aMark.SetMarkArea(ScRange(0, 0, 0, 4, 0, 0));
    m_pDoc->Fill(0, 0, 0, 0, nullptr, aMark, 4, FILL_TO_RIGHT, FILL_SIMPLE);
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(*m_pDoc, aA1));

    // Each cell position is cached separately. Every copy stays #BUSY! until its reply arrives.
    for (SCCOL nCol = 1; nCol <= 4; ++nCol)
    {
        const ScAddress aCopy(nCol, 0, 0);
        CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aCopy));
        completeImage(kPngTallB64);
        CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(*m_pDoc, aCopy));
    }
    std::string aLast;
    CPPUNIT_ASSERT_EQUAL(0, takeRequests(aLast));

    m_pDoc->DeleteTab(0);
}

// Inserting a row above an image cell should shift the cell and keep its image.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageInsertRow)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aB2(1, 1, 0);
    enterImageCell(*m_pDoc, aB2);

    CPPUNIT_ASSERT(m_pDoc->InsertRow(ScRange(0, 0, 0, m_pDoc->MaxCol(), 0, 0)));
    const ScAddress aB3(1, 2, 0);
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(*m_pDoc, aB3));

    m_pDoc->DeleteTab(0);
}

// Undoing the deletion of a sheet should restore its image cell without sending a new
// request on recalculation.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageDeleteSheetUndo)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // Add a second sheet to allow deleting Py.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    m_pDoc->InsertTab(1, u"Other"_ustr);
    const ScAddress aB2(1, 1, 0);
    enterImageCell(*m_pDoc, aB2);

    CPPUNIT_ASSERT(m_xDocShell->GetDocFunc().DeleteTable(0, true));
    m_pDoc->GetUndoManager()->Undo();

    // Recalculating the restored cell should reuse the cached image.
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(*m_pDoc, aB2));
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(*m_pDoc, aB2));
    std::string aLast;
    CPPUNIT_ASSERT_EQUAL(0, takeRequests(aLast));

    m_pDoc->DeleteTab(1);
    m_pDoc->DeleteTab(0);
}

// Undoing Delete Contents on an image cell should restore the cell and its image.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageDeleteContentsUndo)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aB2(1, 1, 0);
    enterImageCell(*m_pDoc, aB2);

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    aMark.SetMarkArea(ScRange(aB2));
    CPPUNIT_ASSERT(
        m_xDocShell->GetDocFunc().DeleteContents(aMark, InsertDeleteFlags::CONTENTS, true, false));
    CPPUNIT_ASSERT(!m_pDoc->GetFormulaCell(aB2));

    m_pDoc->GetUndoManager()->Undo();
    CPPUNIT_ASSERT_EQUAL(Size(1, 2), imageSizeAt(*m_pDoc, aB2));

    m_pDoc->DeleteTab(0);
}

// Error cases: image errors
// An error in the user's code should clear a previous image and show #VALUE!.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageErrorClears)
{
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetValue(aB1, 1.0);
    m_pDoc->SetString(aA1, u"=PY(\"plot\";B1)"_ustr);
    m_pDoc->CalcAll();
    completeImage(kPngTallB64);
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA1)->GetCellResultType() == formula::svImage);

    // Trigger a recalculation and reply with an error.
    m_pDoc->SetValue(aB1, 2.0);
    m_pDoc->CalcAll();
    tools::JsonWriter aWriter;
    aWriter.put("id", takeOneRequestId());
    aWriter.put("status", "error");
    aWriter.put("error", "boom");
    complete(aWriter.finishAndGetAsOString());

    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA1)->GetCellResultType() != formula::svImage);

    m_pDoc->DeleteTab(0);
}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
