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

#include <clipparam.hxx>
#include <conditio.hxx>
#include <docfunc.hxx>
#include <docoptio.hxx>
#include <document.hxx>
#include <formulacell.hxx>
#include <globalnames.hxx>
#include <markdata.hxx>
#include <rangenam.hxx>
#include <scopetools.hxx>
#include <simpleformulacalc.hxx>
#include <sortparam.hxx>
#include <undomanager.hxx>
#include <validat.hxx>

#include <bridge.h>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <com/sun/star/beans/PropertyAttribute.hpp>
#include <com/sun/star/beans/XPropertyContainer.hpp>
#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/document/XDocumentProperties.hpp>
#include <com/sun/star/document/XDocumentPropertiesSupplier.hpp>
#include <formula/errorcodes.hxx>
#include <tools/json_writer.hxx>
#include <vcl/graph.hxx>
#include <vcl/scheduler.hxx>
#include <vcl/svapp.hxx>

#include <algorithm>
#include <initializer_list>
#include <map>
#include <memory>
#include <sstream>
#include <stdlib.h>
#include <string>
#include <string_view>
#include <utility>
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

struct CollectedRequest
{
    std::string id;
    std::string code;
    std::string data; // empty if the call has no data argument
    std::string initScript; // empty if the document has no init script
    bool shared = false;
};

int collectRequest(void* pUserData, const pythoncompute_request* pRequest)
{
    if (Application::GetSolarMutex().IsCurrentThread())
        return 0;
    CollectedRequest& rCollected
        = static_cast<std::vector<CollectedRequest>*>(pUserData)->emplace_back();
    rCollected.id.assign(pRequest->id, pRequest->idLen);
    rCollected.code.assign(pRequest->code, pRequest->codeLen);
    if (pRequest->data)
        rCollected.data.assign(pRequest->data, pRequest->dataLen);
    if (pRequest->initScript)
        rCollected.initScript.assign(pRequest->initScript, pRequest->initScriptLen);
    rCollected.shared = pRequest->shared != 0;
    return 1;
}

// Take queued requests into rRequests without holding SolarMutex and return the count.
int takePythonRequests(std::vector<CollectedRequest>& rRequests)
{
    SolarMutexReleaser aReleaser; // take_requests must run without Solar
    return pythoncompute_take_requests(collectRequest, &rRequests);
}

// Complete rRequest with numeric fResult.
void answerPython(const CollectedRequest& rRequest, double fResult)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", rRequest.id);
    aWriter.put("status", "ok");
    aWriter.put("result", fResult);
    complete(aWriter.finishAndGetAsOString());
}

/** Parses a 2D JSON data grid into cell strings and compares it against aExpected. */
void assertDataGrid(const std::string& rJson,
                    std::initializer_list<std::initializer_list<std::string_view>> aExpected)
{
    boost::property_tree::ptree aTree;
    std::istringstream aStream(rJson);
    boost::property_tree::read_json(aStream, aTree);
    CPPUNIT_ASSERT_EQUAL(aExpected.size(), aTree.size());
    auto itRow = aTree.begin();
    for (const auto& rExpectedRow : aExpected)
    {
        const boost::property_tree::ptree& rActualRow = itRow->second;
        CPPUNIT_ASSERT_EQUAL(rExpectedRow.size(), rActualRow.size());
        auto itCell = rActualRow.begin();
        for (const std::string_view& sExpected : rExpectedRow)
        {
            CPPUNIT_ASSERT_EQUAL(std::string(sExpected), itCell->second.get_value<std::string>());
            ++itCell;
        }
        ++itRow;
    }
}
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
    // A range or matrix argument that holds an error other than Busy passes the error to Python
    // as text, and the add-in is called.
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    // A1:A2 holds a value and #N/A. B1 passes A1:A2 as a range, C1 as a matrix.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    const ScAddress aB1(1, 0, 0);
    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetValue(aA1, 1.0);
    m_pDoc->SetString(aA2, u"=NA()"_ustr);
    m_pDoc->SetString(aB1, u"=PY(\"result=1\";A1:A2)"_ustr);
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(aC1.Col(), aC1.Row(), aC1.Col(), aC1.Row(), aMark,
                                u"=PY(\"result=1+0\";A1:A2*1)"_ustr);
    m_pDoc->CalcAll();

    // Neither cell is Err:504: both send their requests and wait.
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, m_pDoc->GetErrCode(aC1));

    // Both requests carry #N/A as text; answer each and check the values.
    std::vector<CollectedRequest> aRequests;
    CPPUNIT_ASSERT_EQUAL(2, takePythonRequests(aRequests));
    for (const CollectedRequest& rRequest : aRequests)
    {
        assertDataGrid(rRequest.data, { { "1" }, { "#N/A" } });
        answerPython(rRequest, 7.0);
    }
    m_pDoc->CalcAll();
    for (const ScAddress& rPos : { aB1, aC1 })
    {
        CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(rPos));
        CPPUNIT_ASSERT_EQUAL(7.0, m_pDoc->GetValue(rPos));
    }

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

namespace
{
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

void setKitSession(const char* pSession)
{
    if (pSession)
        setenv("COOL_PYTHON_COMPUTE_SESSION", pSession, 1);
    else
        unsetenv("COOL_PYTHON_COMPUTE_SESSION");
}

// Set user-defined property PythonSharedSession = true on the document.
void addPythonSharedSessionProperty(const ScDocShell& rDocShell)
{
    cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xSupplier(
        rDocShell.SfxObjectShell::GetModel(), cpo::uno::UNO_QUERY_THROW);
    xSupplier->getDocumentProperties()->getUserDefinedProperties()->addProperty(
        u"PythonSharedSession"_ustr, css::beans::PropertyAttribute::REMOVABLE,
        cpo::uno::Any(true));
}

// Answer rRequest as the service does, with the flat list rValues.
void answerPythonList(const CollectedRequest& rRequest, const std::vector<double>& rValues)
{
    tools::JsonWriter aWriter;
    aWriter.put("id", rRequest.id);
    aWriter.put("status", "ok");
    {
        auto aResult = aWriter.startArray("result");
        for (double fValue : rValues)
            aWriter.putSimpleValue(fValue);
    }
    complete(aWriter.finishAndGetAsOString());
}

// Take queued requests and return 's' for shared or '-' for isolated per request.
std::string takeSharedFlags()
{
    std::vector<CollectedRequest> aRequests;
    takePythonRequests(aRequests);
    std::string aShared;
    for (const CollectedRequest& rRequest : aRequests)
        aShared += rRequest.shared ? 's' : '-';
    return aShared;
}

// Test whether the formula cell at rPos holds FormulaError::Busy without recalculating.
bool isBusyCell(const ScDocument& rDoc, const ScAddress& rPos)
{
    const ScFormulaCell* pCell = rDoc.GetFormulaCell(rPos);
    CPPUNIT_ASSERT(pCell);
    return pCell->GetRawError() == FormulaError::Busy;
}
}

// Shared session: configuration and reruns

// In document session mode, =PY() calls should request the shared session only when
// PythonSharedSession is true.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeDocumentAsksSharedSession)
{
    PythonComputeScope aScope;
    setKitSession("document");

    m_pDoc->InsertTab(0, u"Py"_ustr);
    m_pDoc->SetString(ScAddress(0, 0, 0), u"=PY(\"result=1\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(std::string("-"), takeSharedFlags());

    addPythonSharedSessionProperty(*m_xDocShell);
    m_pDoc->SetString(ScAddress(0, 1, 0), u"=PY(\"result=2\")"_ustr);
    m_pDoc->CalcAll();
    // Enabling the property should re-send A1 as shared alongside A2.
    CPPUNIT_ASSERT_EQUAL(std::string("ss"), takeSharedFlags());

    m_pDoc->DeleteTab(0);
}

// In a shared session, identical formulas in different cells should run once each,
// duplicate calls in one cell should share one run, and a full recalculation should rerun all.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedTwinCellsRunOnce)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    const ScAddress aA3(0, 2, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=5\")"_ustr);
    m_pDoc->SetString(aA2, u"=PY(\"result=5\")"_ustr);
    // While pending, A3 shows #BUSY!. Check its settled value after completion.
    m_pDoc->SetString(aA3, u"=PY(\"result=5\")+PY(\"result=5\")"_ustr);
    // Run initial evaluation first, then a full recalculation.
    for (int nRecalc = 0; nRecalc < 2; ++nRecalc)
    {
        // Expect one request per cell.
        m_pDoc->CalcAll();
        aRequests.clear();
        CPPUNIT_ASSERT_EQUAL(3, takePythonRequests(aRequests));
        CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA2));
        for (const CollectedRequest& rRequest : aRequests)
            answerPython(rRequest, 5.0);
        // Repeated tree recalculations should not resend once each cell settles on its result.
        int nEmits = 0;
        for (int i = 0; i < 3; ++i)
        {
            m_pDoc->CalcFormulaTree();
            nEmits += takePythonRequests(aRequests);
        }
        CPPUNIT_ASSERT_EQUAL(0, nEmits);
        CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));
        CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA2));
        CPPUNIT_ASSERT_EQUAL(u"10"_ustr, m_pDoc->GetString(aA3));
    }

    m_pDoc->DeleteTab(0);
}

// Recalculating a settled shared cell should keep its previous value until the rerun
// request is drained, then show #BUSY! until the new result arrives.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedRerunNotifiesAfterDrain)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // Run A1 once and settle its value.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=5\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 5.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT(!isBusyCell(*m_pDoc, aA1));

    // Recalculating queues a rerun while keeping 5 until drained.
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT(!isBusyCell(*m_pDoc, aA1));
    // Draining sends the rerun and switches A1 to #BUSY!.
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT(isBusyCell(*m_pDoc, aA1));
    // Completing the rerun replaces the old value.
    answerPython(aRequests.back(), 6.0);
    CPPUNIT_ASSERT_EQUAL(u"6"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT(!isBusyCell(*m_pDoc, aA1));

    m_pDoc->DeleteTab(0);
}

// Redefining a named range passed as data in a shared session should send one request
// with the new value.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedNameRedefineReruns)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // Settle B1 with IN pointing to A1.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    m_pDoc->SetValue(ScAddress(0, 0, 0), 1.0);
    m_pDoc->SetValue(ScAddress(0, 1, 0), 2.0);
    m_pDoc->GetRangeName().insert(
        std::make_unique<ScRangeData>(*m_pDoc, u"IN"_ustr, u"$Py.$A$1"_ustr));
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetString(aB1, u"=PY(\"result=data\";IN)"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 1.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"1"_ustr, m_pDoc->GetString(aB1));

    // Point IN to A2 and verify B1 sends one request with A2's value.
    std::map<OUString, ScRangeName> aNewNames;
    aNewNames[STR_GLOBAL_RANGE_NAME].insert(
        std::make_unique<ScRangeData>(*m_pDoc, u"IN"_ustr, u"$Py.$A$2"_ustr));
    m_xDocShell->GetDocFunc().ModifyAllRangeNames(aNewNames);
    m_pDoc->CalcAll();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    const CollectedRequest& rRequest = aRequests.back();
    CPPUNIT_ASSERT(rRequest.data.find('2') != std::string::npos);
    answerPython(rRequest, 2.0);
    CPPUNIT_ASSERT_EQUAL(u"2"_ustr, m_pDoc->GetString(aB1));

    m_pDoc->DeleteTab(0);
}

// Inserting a row above a shared =PY() cell should rerun it once at its new address
// and settle without another request.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedInsertRowRunsOnce)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // Settle A1 first.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=5\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 5.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));

    // Insert a row to shift the cell to A2 and verify it runs once there.
    CPPUNIT_ASSERT(m_pDoc->InsertRow(ScRange(0, 0, 0, m_pDoc->MaxCol(), 0, 0)));
    const ScAddress aA2(0, 1, 0);
    m_pDoc->CalcAll();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 5.0);
    // Settling the new result should send nothing further.
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA2));
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));

    m_pDoc->DeleteTab(0);
}

// Overwriting a shared =PY() cell with a value should send nothing, and undoing should
// restore the formula and rerun it once.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedUndoEditReruns)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // Settle A1 first.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=5\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 5.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));

    // Overwrite A1 with a plain value.
    CPPUNIT_ASSERT(m_xDocShell->GetDocFunc().SetValueCell(aA1, 7.0, true));
    CPPUNIT_ASSERT_EQUAL(7.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));

    // Undo to restore the formula and rerun it once.
    m_xDocShell->GetUndoManager()->Undo();
    CPPUNIT_ASSERT_EQUAL(CELLTYPE_FORMULA, m_pDoc->GetCellType(aA1));
    m_pDoc->CalcAll();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA1));
    answerPython(aRequests.back(), 5.0);
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));

    m_pDoc->DeleteTab(0);
}

// A cell with two distinct shared =PY() calls should settle once both finish, and a full
// recalculation should rerun both calls.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedMultiCallCellSettles)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // Initial evaluation sends the first call while the second waits.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")+PY(\"result=2\")"_ustr);
    m_pDoc->CalcAll();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));

    for (int nRecalc = 0; nRecalc < 2; ++nRecalc)
    {
        // Answer queued requests and recalculate after each, capped at 8 to catch loops.
        for (std::size_t i = 0; i < aRequests.size() && i < 8; ++i)
        {
            const CollectedRequest& rRequest = aRequests[i];
            answerPython(rRequest, rRequest.code.find("result=1") != std::string::npos ? 1.0 : 2.0);
            m_pDoc->CalcFormulaTree();
            takePythonRequests(aRequests);
        }
        // Request count depends on evaluation order. Verify the loop terminates.
        CPPUNIT_ASSERT_LESS(std::size_t(8), aRequests.size());
        // Further recalculations should send nothing once settled.
        for (int i = 0; i < 3; ++i)
        {
            m_pDoc->CalcFormulaTree();
            CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
        }
        CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(aA1));
        CPPUNIT_ASSERT(!isBusyCell(*m_pDoc, aA1));

        if (nRecalc + 1 < 2)
        {
            // A full recalculation on the settled cell should send both calls.
            aRequests.clear();
            m_pDoc->CalcAll();
            CPPUNIT_ASSERT_EQUAL(2, takePythonRequests(aRequests));
        }
    }

    m_pDoc->DeleteTab(0);
}

// A shared =PY() cell in an iterative cycle should run once and converge without
// re-triggering requests during iteration.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedIterationRunsOnce)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    ScDocOptions aDocOpts = m_pDoc->GetDocOptions();
    aDocOpts.SetIter(true);
    m_pDoc->SetDocOptions(aDocOpts);
    std::vector<CollectedRequest> aRequests;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=5\")+B1"_ustr);
    // Return a number while A1 is pending to let the cycle converge after A1 finishes.
    m_pDoc->SetString(ScAddress(1, 0, 0), u"=IF(ISNUMBER(A1);A1;0)*0"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    // Completing A1 should converge with no extra requests.
    answerPython(aRequests.back(), 5.0);
    int nEmits = 0;
    for (int i = 0; i < 3; ++i)
    {
        m_pDoc->CalcFormulaTree();
        nEmits += takePythonRequests(aRequests);
    }
    CPPUNIT_ASSERT_EQUAL(0, nEmits);
    CPPUNIT_ASSERT_EQUAL(5.0, m_pDoc->GetValue(aA1));

    m_pDoc->DeleteTab(0);
    aDocOpts.SetIter(false);
    m_pDoc->SetDocOptions(aDocOpts);
}

// Shared session: reset

// Resetting the shared session should rerun a finished cell even if it was never
// recalculated after its first result arrived.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSessionResetRerunsUnclaimedResult)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=5\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    // Complete A1 without recalculating to simulate an unpainted or manual-calc cell.
    answerPython(aRequests.back(), 5.0);
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    CPPUNIT_ASSERT(isBusyCell(*m_pDoc, aA1));

    // Resetting the session should rerun A1 on the next calculation.
    pythoncompute_session_reset();
    aRequests.clear();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA1));
    answerPython(aRequests.back(), 5.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT(!isBusyCell(*m_pDoc, aA1));

    // A subsequent reset should rerun the settled cell again.
    pythoncompute_session_reset();
    aRequests.clear();
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 5.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));

    m_pDoc->DeleteTab(0);
}

// Session reset should dirty and recalculate only =PY() and =PYTHON() cells (including
// calls via defined names), leaving other formulas untouched.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSessionResetDirtiesOnlyPythonCells)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // Set up direct =PY(), =PYTHON(), a plain formula, and =PY() via a defined name.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    const ScAddress aA3(0, 2, 0);
    const ScAddress aA4(0, 3, 0);
    m_pDoc->GetRangeName().insert(
        std::make_unique<ScRangeData>(*m_pDoc, u"PYCALL"_ustr, u"PY(\"result=3\")"_ustr));
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")"_ustr);
    m_pDoc->SetString(aA2, u"=PYTHON(\"result=2\")"_ustr);
    m_pDoc->SetString(aA3, u"=1+1"_ustr);
    m_pDoc->SetString(aA4, u"=PYCALL"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(3, takePythonRequests(aRequests));
    answerPython(aRequests[0], 1.0);
    answerPython(aRequests[1], 2.0);
    answerPython(aRequests[2], 3.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"1"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT_EQUAL(u"2"_ustr, m_pDoc->GetString(aA2));
    CPPUNIT_ASSERT_EQUAL(u"3"_ustr, m_pDoc->GetString(aA4));
    CPPUNIT_ASSERT(!m_pDoc->GetFormulaCell(aA1)->GetDirty());
    CPPUNIT_ASSERT(!m_pDoc->GetFormulaCell(aA2)->GetDirty());
    CPPUNIT_ASSERT(!m_pDoc->GetFormulaCell(aA4)->GetDirty());
    CPPUNIT_ASSERT(!m_pDoc->GetFormulaCell(aA3)->GetDirty());

    // Reset should dirty A1, A2, and A4 but not A3.
    pythoncompute_session_reset();
    m_pDoc->SetAddInCellsDirty(u"org.collaboraoffice.sheet.addin.PythonComputeFunctions");
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA1)->GetDirty());
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA2)->GetDirty());
    CPPUNIT_ASSERT(m_pDoc->GetFormulaCell(aA4)->GetDirty());
    CPPUNIT_ASSERT(!m_pDoc->GetFormulaCell(aA3)->GetDirty());

    aRequests.clear();
    // Recalculate only dirty cells and their dependents.
    m_pDoc->CalcFormulaTree(false, false, false);
    CPPUNIT_ASSERT_EQUAL(3, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA2));
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aA4));
    CPPUNIT_ASSERT_EQUAL(u"2"_ustr, m_pDoc->GetString(aA3));
    CPPUNIT_ASSERT(!m_pDoc->GetFormulaCell(aA3)->GetDirty());

    m_pDoc->DeleteTab(0);
}

// Non-claiming evaluations

// Function Wizard evaluations should run once on their own key and reuse the result
// without triggering reruns on repeated evaluations.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedFunctionWizardRunsNothing)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // Settle A1 first.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=5\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 5.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));

    // First wizard evaluation queues its own request.
    {
        ScSimpleFormulaCalculator aCalc(*m_pDoc, aA1, u"=PY(\"result=5\")"_ustr, false);
        CPPUNIT_ASSERT_EQUAL(FormulaError::Busy, aCalc.GetErrCode());
    }
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 5.0);
    // Two repeated evaluations should reuse the result with no new requests.
    for (int i = 0; i < 2; ++i)
    {
        ScSimpleFormulaCalculator aCalc(*m_pDoc, aA1, u"=PY(\"result=5\")"_ustr, false);
        CPPUNIT_ASSERT_EQUAL(5.0, aCalc.GetValue());
        CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    }

    m_pDoc->DeleteTab(0);
}

// Conditional format and validation formulas using =PY() should share one cached run
// and not trigger reruns on repeated checks.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedConditionFormulasClaimNothing)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // Settle A1 first.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=5\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 5.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));

    {
        ScConditionEntry aEntry(ScConditionMode::Direct, u"PY(\"result=5\")=5"_ustr, u""_ustr,
                                *m_pDoc, aA1, u""_ustr, u""_ustr,
                                formula::FormulaGrammar::GRAM_DEFAULT,
                                formula::FormulaGrammar::GRAM_DEFAULT);
        const ScValidationData aValid(SC_VALID_CUSTOM, ScConditionMode::Direct,
                                      u"PY(\"result=5\")=5"_ustr, u""_ustr, *m_pDoc, aA1);
        const ScRefCellValue aCell(*m_pDoc, aA1);
        // First conditional format check queues one request.
        aEntry.IsCellValid(aCell, aA1);
        aRequests.clear();
        CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
        answerPython(aRequests.back(), 5.0);
        // Repeated condition and validation checks should send nothing.
        for (int i = 0; i < 2; ++i)
        {
            CPPUNIT_ASSERT(aEntry.IsCellValid(aCell, aA1));
            CPPUNIT_ASSERT(aValid.IsDataValid(aCell, aA1));
            CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
        }
    }
    // A1 should keep its own value.
    CPPUNIT_ASSERT_EQUAL(u"5"_ustr, m_pDoc->GetString(aA1));

    m_pDoc->DeleteTab(0);
}

// MULTIPLE.OPERATIONS over a shared =PY() cell should settle without repeated reruns.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedTableOpSettles)
{
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // B1 passes A1 as data, and B2 evaluates B1 with A2 substituted.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aB1(1, 0, 0);
    const ScAddress aB2(1, 1, 0);
    m_pDoc->SetValue(ScAddress(0, 0, 0), 1.0);
    m_pDoc->SetString(aB1, u"=PY(\"result=data\";A1)"_ustr);
    m_pDoc->SetValue(ScAddress(0, 1, 0), 2.0);
    m_pDoc->SetString(aB2, u"=MULTIPLE.OPERATIONS($B$1;$A$1;A2)"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(2, takePythonRequests(aRequests)); // data 1 for B1, data 2 inside B2

    // Answer each request with its digit and recalculate, capped at 8 to catch loops.
    for (std::size_t i = 0; i < aRequests.size() && i < 8; ++i)
    {
        const CollectedRequest& rRequest = aRequests[i];
        const std::string::size_type nDigit = rRequest.data.find_first_of("0123456789");
        CPPUNIT_ASSERT(nDigit != std::string::npos);
        answerPython(rRequest, rRequest.data[nDigit] - '0');
        m_pDoc->CalcFormulaTree();
        takePythonRequests(aRequests);
    }
    // Request count depends on evaluation order. Verify the loop terminates.
    CPPUNIT_ASSERT_LESS(std::size_t(8), aRequests.size());
    // Further recalculations should send nothing once settled.
    for (int i = 0; i < 3; ++i)
    {
        m_pDoc->CalcFormulaTree();
        CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    }
    CPPUNIT_ASSERT_EQUAL(u"1"_ustr, m_pDoc->GetString(aB1));
    CPPUNIT_ASSERT_EQUAL(u"2"_ustr, m_pDoc->GetString(aB2));

    m_pDoc->DeleteTab(0);
}

// Pending and busy inputs

// A =PY() cell whose input cell or range is #BUSY! should stay #BUSY! without sending a
// request until the input finishes.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputePendingInputWaits)
{
    PythonComputeScope aScope;
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // Only A1 should queue a request while B1 and C1 wait as #BUSY!.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aB1(1, 0, 0);
    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetString(ScAddress(0, 0, 0), u"=PY(\"result=3\")"_ustr);
    m_pDoc->SetString(aB1, u"=PY(\"result=data\";A1)"_ustr);
    m_pDoc->SetString(aC1, u"=PY(\"result=data\";A1:A2)"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT(aRequests.back().code.find("result=3") != std::string::npos);
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aB1));
    CPPUNIT_ASSERT(isBusyCell(*m_pDoc, aB1));
    CPPUNIT_ASSERT(isBusyCell(*m_pDoc, aC1));

    // Completing A1 should let B1 and C1 send requests with 3, never #BUSY!.
    answerPython(aRequests.back(), 3.0);
    m_pDoc->CalcFormulaTree();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(2, takePythonRequests(aRequests));
    for (const CollectedRequest& rRequest : aRequests)
    {
        CPPUNIT_ASSERT_EQUAL(std::string::npos, rRequest.data.find("#BUSY!"));
        CPPUNIT_ASSERT(rRequest.data.find('3') != std::string::npos);
    }

    m_pDoc->DeleteTab(0);
}

// Range orientation

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeRangeRequestOrientation)
{
    // A range reaches the service as a list of rows, so a column and a row with equal values
    // are two requests, not one shared cached request.
    PythonComputeScope aScope;
    std::vector<CollectedRequest> aRequests;
    m_pDoc->InsertTab(0, u"Py"_ustr);

    // A1:A3 and C1:E1 both hold 1, 2, 3.
    const ScAddress aA1(0, 0, 0), aA2(0, 1, 0), aA3(0, 2, 0);
    const ScAddress aC1(2, 0, 0), aD1(3, 0, 0), aE1(4, 0, 0);
    m_pDoc->SetValue(aA1, 1.0);
    m_pDoc->SetValue(aA2, 2.0);
    m_pDoc->SetValue(aA3, 3.0);
    m_pDoc->SetValue(aC1, 1.0);
    m_pDoc->SetValue(aD1, 2.0);
    m_pDoc->SetValue(aE1, 3.0);

    // G1 sends the column, G2 the row.
    const ScAddress aG1(6, 0, 0), aG2(6, 1, 0);
    m_pDoc->SetString(aG1, u"=PY(\"result=data\";A1:A3)"_ustr);
    m_pDoc->SetString(aG2, u"=PY(\"result=data\";C1:E1)"_ustr);
    m_pDoc->CalcAll();
    // Two requests: the data differs, so the cache key differs.
    CPPUNIT_ASSERT_EQUAL(2, takePythonRequests(aRequests));

    // The column is a list of one-cell rows, the row one list of three.
    int nColumnRequests = 0;
    int nRowRequests = 0;
    for (const CollectedRequest& rRequest : aRequests)
    {
        boost::property_tree::ptree aTree;
        std::istringstream aStream(rRequest.data);
        boost::property_tree::read_json(aStream, aTree);
        if (aTree.size() == 3)
        {
            double fExpected = 1.0;
            for (const auto& rRow : aTree)
            {
                CPPUNIT_ASSERT_EQUAL(size_t(1), rRow.second.size());
                const double fCell = rRow.second.begin()->second.get_value<double>();
                CPPUNIT_ASSERT_DOUBLES_EQUAL(fExpected, fCell, 1e-12);
                fExpected += 1.0;
            }
            ++nColumnRequests;
        }
        else
        {
            CPPUNIT_ASSERT_EQUAL(size_t(1), aTree.size());
            const boost::property_tree::ptree& rRow = aTree.begin()->second;
            CPPUNIT_ASSERT_EQUAL(size_t(3), rRow.size());
            double fExpected = 1.0;
            for (const auto& rCell : rRow)
            {
                CPPUNIT_ASSERT_DOUBLES_EQUAL(fExpected, rCell.second.get_value<double>(), 1e-12);
                fExpected += 1.0;
            }
            ++nRowRequests;
        }
        answerPython(rRequest, 0.0);
    }
    CPPUNIT_ASSERT_EQUAL(1, nColumnRequests);
    CPPUNIT_ASSERT_EQUAL(1, nRowRequests);

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeRangeResultOrientation)
{
    // A flat result list fills a column.
    PythonComputeScope aScope;
    std::vector<CollectedRequest> aRequests;
    m_pDoc->InsertTab(0, u"Py"_ustr);

    // I1:I3 is a column matrix formula shaped like the result it asks for.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(8, 0, 8, 2, aMark, u"=PY(\"result=[1,2,3]\")"_ustr); // I1:I3
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(std::string("result=[1,2,3]"), aRequests[0].code);
    answerPythonList(aRequests[0], { 1.0, 2.0, 3.0 });

    m_pDoc->CalcAll();
    // The result is cached, so the recalc sends nothing.
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));

    // A flat result is a column, so it fills down.
    const ScAddress aI1(8, 0, 0), aI2(8, 1, 0), aI3(8, 2, 0);
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aI1));
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aI2));
    CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(aI3));

    m_pDoc->DeleteTab(0);
}

// Error cells as arguments

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorArguments)
{
    // A bare reference propagates its error and Python is not called; a range mixing an error
    // and an empty cell passes the error text and "".
    PythonComputeScope aScope;
    std::vector<CollectedRequest> aRequests;

    // A2 is #DIV/0!, A4 is #N/A, and A5 is empty.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA2(0, 1, 0), aA4(0, 3, 0);
    const ScAddress aB1(1, 0, 0), aB4(1, 3, 0);
    m_pDoc->SetString(aA2, u"=1/0"_ustr);
    m_pDoc->SetString(aA4, u"=NA()"_ustr);

    // B1: the bare reference propagates; no request.
    m_pDoc->SetString(aB1, u"=PY(\"result=0\";A2)"_ustr);
    // B4: error and empty in one range.
    m_pDoc->SetString(aB4, u"=PY(\"result=len(data)+2\";A4:A5)"_ustr);

    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::DivisionByZero, m_pDoc->GetErrCode(aB1));

    // Only B4 sends a request; the empty cell is "".
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(std::string("result=len(data)+2"), aRequests[0].code);
    assertDataGrid(aRequests[0].data, { { "#N/A" }, { "" } });
    answerPython(aRequests[0], 1.0);

    // B4 takes the answer, and a recalculation sends nothing more.
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aB4));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aB4));

    m_pDoc->DeleteTab(0);
}

// Init script and session property changes

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeInitScript)
{
    // The PythonInitScript property goes in every =PY() request. A change schedules one rerun
    // of only the =PY() cells (leaving unrelated formulas clean) after the event burst settles,
    // and removing the property is a change too. In a shared session a cell that already took its
    // finished result runs again whenever it is recalculated, so any rerun the property events
    // cause is a request.
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // A1 runs once with no script; the settled cell sends nothing more. B1 uses no Python and
    // holds a planted result that only a forced recalculation replaces.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aB1(1, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")"_ustr);
    m_pDoc->SetString(aB1, u"=1+1"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(std::string(), aRequests.back().initScript);
    answerPython(aRequests.back(), 1.0);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aB1));
    m_pDoc->GetFormulaCell(aB1)->SetResultDouble(999.0);
    CPPUNIT_ASSERT_EQUAL(999.0, m_pDoc->GetValue(aB1));

    cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xSupplier(
        m_xDocShell->SfxObjectShell::GetModel(), cpo::uno::UNO_QUERY_THROW);
    const cpo::uno::Reference<css::beans::XPropertyContainer> xUser
        = xSupplier->getDocumentProperties()->getUserDefinedProperties();

    // A new script: one deferred recalculation carries it; B1 is not recalculated.
    xUser->addProperty(u"PythonInitScript"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                       cpo::uno::Any(u"import math"_ustr));
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(std::string("import math"), aRequests.front().initScript);
    CPPUNIT_ASSERT_EQUAL(999.0, m_pDoc->GetValue(aB1));
    answerPython(aRequests.front(), 2.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(999.0, m_pDoc->GetValue(aB1));

    // Removing it recalculates once without the script.
    xUser->removeProperty(u"PythonInitScript"_ustr);
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(std::string(), aRequests.front().initScript);
    answerPython(aRequests.front(), 3.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(999.0, m_pDoc->GetValue(aB1));

    // Adding the same text back is a change from absent: one recalculation carries it.
    xUser->addProperty(u"PythonInitScript"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                       cpo::uno::Any(u"import math"_ustr));
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(std::string("import math"), aRequests.front().initScript);
    answerPython(aRequests.front(), 4.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(4.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT_EQUAL(999.0, m_pDoc->GetValue(aB1));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeInitScriptKeepsSharedSession)
{
    // The Properties dialog removes every custom property and adds them back by name, so
    // PythonInitScript returns before PythonSharedSession. The cells end up running in the
    // session the document asks for, with the new script. Also pins that sc and scaddins match
    // on both property names.
    PythonComputeScope aScope;
    setKitSession("document");
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xSupplier(
        m_xDocShell->SfxObjectShell::GetModel(), cpo::uno::UNO_QUERY_THROW);
    const cpo::uno::Reference<css::beans::XPropertyContainer> xUser
        = xSupplier->getDocumentProperties()->getUserDefinedProperties();

    // Both properties settle before the cell exists; A1 then runs once, shared, and the settled
    // cell sends nothing more.
    xUser->addProperty(u"PythonSharedSession"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                       cpo::uno::Any(true));
    xUser->addProperty(u"PythonInitScript"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                       cpo::uno::Any(u"import math"_ustr));
    Scheduler::ProcessEventsToIdle(); // settle the two additions before the cell exists
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT(aRequests.back().shared);
    answerPython(aRequests.back(), 1.0);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));

    // The dialog's OK, with values unchanged or with a new script.
    const auto applyDialog = [&xUser](const OUString& rScript) {
        xUser->removeProperty(u"PythonInitScript"_ustr);
        xUser->removeProperty(u"PythonSharedSession"_ustr);
        xUser->addProperty(u"PythonInitScript"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                           cpo::uno::Any(rScript));
        xUser->addProperty(u"PythonSharedSession"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                           cpo::uno::Any(true));
    };

    // Nothing changed: the burst settles with no recalculation.
    applyDialog(u"import math"_ustr);
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));

    // A new script: exactly one recalculation, shared, carrying it.
    applyDialog(u"import os"_ustr);
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT(aRequests.front().shared);
    CPPUNIT_ASSERT_EQUAL(std::string("import os"), aRequests.front().initScript);
    answerPython(aRequests.front(), 2.0);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));

    // Removing PythonSharedSession triggers one recalculation and switches back to isolated while
    // keeping the init script.
    xUser->removeProperty(u"PythonSharedSession"_ustr);
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT(!aRequests.front().shared);
    CPPUNIT_ASSERT_EQUAL(std::string("import os"), aRequests.front().initScript);

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedSessionChangeRecalcsOnce)
{
    // Document mode: PythonSharedSession absent -> true runs every =PY() cell once in the shared
    // session; true -> false runs each once without it. A property change schedules one
    // recalculation, not one per event.
    PythonComputeScope aScope;
    setKitSession("document");
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, false);
    std::vector<CollectedRequest> aRequests;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")"_ustr);
    m_pDoc->SetString(aA2, u"=PY(\"result=2\")"_ustr);
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests)); // no calculation yet

    cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xSupplier(
        m_xDocShell->SfxObjectShell::GetModel(), cpo::uno::UNO_QUERY_THROW);
    const cpo::uno::Reference<css::beans::XPropertyContainer> xUser
        = xSupplier->getDocumentProperties()->getUserDefinedProperties();

    // Asking for the shared session: both cells run once, shared.
    xUser->addProperty(u"PythonSharedSession"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                       cpo::uno::Any(true));
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(2, takePythonRequests(aRequests));
    for (const CollectedRequest& rRequest : aRequests)
    {
        CPPUNIT_ASSERT(rRequest.shared);
        answerPython(rRequest, rRequest.code.find("result=1") != std::string::npos ? 1.0 : 2.0);
    }

    // Withdrawing it: both run once more, isolated.
    const cpo::uno::Reference<css::beans::XPropertySet> xUserSet(xUser,
                                                                 cpo::uno::UNO_QUERY_THROW);
    xUserSet->setPropertyValue(u"PythonSharedSession"_ustr, cpo::uno::Any(false));
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(2, takePythonRequests(aRequests));
    for (const CollectedRequest& rRequest : aRequests)
    {
        CPPUNIT_ASSERT(!rRequest.shared);
        answerPython(rRequest, rRequest.code.find("result=1") != std::string::npos ? 1.0 : 2.0);
    }

    m_pDoc->DeleteTab(0);
}

// Error cases: deferred or ignored property changes

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeInitScriptDeferredKeepsBaseline)
{
    // A change the idle sees during an undo action, a recalculation or an interpretation sends
    // nothing, then or when that ends. The next property change, here an unrelated one, still
    // sees it and runs the cell once with the new script.
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // A1 runs once with no script; the settled cell sends nothing more.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    answerPython(aRequests.back(), 1.0);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));

    cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xSupplier(
        m_xDocShell->SfxObjectShell::GetModel(), cpo::uno::UNO_QUERY_THROW);
    const cpo::uno::Reference<css::beans::XPropertyContainer> xUser
        = xSupplier->getDocumentProperties()->getUserDefinedProperties();
    const cpo::uno::Reference<css::beans::XPropertySet> xUserSet(xUser,
                                                                 cpo::uno::UNO_QUERY_THROW);

    struct InUndoGuard
    {
        explicit InUndoGuard(ScDocShell& rShell) : mrShell(rShell) { mrShell.SetInUndo(true); }
        ~InUndoGuard() { mrShell.SetInUndo(false); }
        ScDocShell& mrShell;
    };
    struct InterpretGuard
    {
        explicit InterpretGuard(ScDocument& rDoc) : mrDoc(rDoc) { mrDoc.IncInterpretLevel(); }
        ~InterpretGuard() { mrDoc.DecInterpretLevel(); }
        ScDocument& mrDoc;
    };

    // After the deferred change: nothing is sent, and an unrelated property sends it once.
    const auto checkAppliedByNextChange
        = [&](const OUString& rOther, const std::string& rScript, double fResult) {
              Scheduler::ProcessEventsToIdle();
              aRequests.clear();
              CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
              xUser->addProperty(rOther, css::beans::PropertyAttribute::REMOVABLE,
                                 cpo::uno::Any(true));
              Scheduler::ProcessEventsToIdle();
              CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
              CPPUNIT_ASSERT_EQUAL(rScript, aRequests.front().initScript);
              answerPython(aRequests.front(), fResult);
              m_pDoc->CalcAll();
              CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
          };

    // During an undo action the idle leaves the baseline, so nothing is sent; the next property
    // change applies it.
    {
        InUndoGuard aInUndo(*m_xDocShell);
        xUser->addProperty(u"PythonInitScript"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                           cpo::uno::Any(u"import math"_ustr));
        Scheduler::ProcessEventsToIdle();
        CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    }
    checkAppliedByNextChange(u"OtherUndo"_ustr, "import math", 2.0);
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aA1));

    // During a document recalculation the same: nothing is sent; the next property change
    // applies it.
    {
        ScDocShellRecalcGuard aRecalc(*m_pDoc);
        xUserSet->setPropertyValue(u"PythonInitScript"_ustr, cpo::uno::Any(u"import os"_ustr));
        Scheduler::ProcessEventsToIdle();
        CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    }
    checkAppliedByNextChange(u"OtherRecalc"_ustr, "import os", 3.0);
    CPPUNIT_ASSERT_EQUAL(3.0, m_pDoc->GetValue(aA1));

    // During an interpretation the same: nothing is sent; the next property change applies it.
    {
        InterpretGuard aInterpret(*m_pDoc);
        xUserSet->setPropertyValue(u"PythonInitScript"_ustr, cpo::uno::Any(u"import re"_ustr));
        Scheduler::ProcessEventsToIdle();
        CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    }
    checkAppliedByNextChange(u"OtherInterpret"_ustr, "import re", 4.0);
    CPPUNIT_ASSERT_EQUAL(4.0, m_pDoc->GetValue(aA1));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSharedSessionIgnoredOutsideDocumentMode)
{
    // Control: in isolated mode the AddIn ignores PythonSharedSession, so changing only it hits
    // the cached result and sends no request; changing PythonInitScript still sends an isolated
    // request.
    PythonComputeScope aScope;
    setKitSession("isolated");
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // A1 runs once with no script; the settled cell sends nothing more.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=1\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT(!aRequests.front().shared);
    answerPython(aRequests.front(), 1.0);
    m_pDoc->CalcAll();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aA1));

    cpo::uno::Reference<css::document::XDocumentPropertiesSupplier> xSupplier(
        m_xDocShell->SfxObjectShell::GetModel(), cpo::uno::UNO_QUERY_THROW);
    const cpo::uno::Reference<css::beans::XPropertyContainer> xUser
        = xSupplier->getDocumentProperties()->getUserDefinedProperties();

    // In isolated mode PythonSharedSession does not change the request key, so nothing is queued.
    xUser->addProperty(u"PythonSharedSession"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                       cpo::uno::Any(true));
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aA1));

    // PythonInitScript applies in every session mode, so adding it sends one isolated request.
    xUser->addProperty(u"PythonInitScript"_ustr, css::beans::PropertyAttribute::REMOVABLE,
                       cpo::uno::Any(u"import math"_ustr));
    Scheduler::ProcessEventsToIdle();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT(!aRequests.front().shared);
    CPPUNIT_ASSERT_EQUAL(std::string("import math"), aRequests.front().initScript);
    answerPython(aRequests.front(), 2.0);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(aA1));

    m_pDoc->DeleteTab(0);
}

// Error cases: pending and derived error inputs

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeDerivedErrorInputWaits)
{
    // Passes without this change; guards IsControlError: Busy is never sent as text.
    // A formula calculated from a pending =PY() cell is Busy too: a =PY() whose range argument
    // holds such a cell, or whose matrix argument is calculated from the pending cell, is Busy
    // and waits for the result.
    PythonComputeScope aScope;
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // A1 is pending and B1 is Busy while it waits. C1 reads B1:B2 as a range, D1 reads A1:A2*2
    // and F1 reads B1:B2*1 as matrices.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0), aA2(0, 1, 0), aB1(1, 0, 0), aB2(1, 1, 0);
    const ScAddress aC1(2, 0, 0), aD1(3, 0, 0), aF1(5, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=3\")"_ustr);
    m_pDoc->SetValue(aA2, 5.0);
    m_pDoc->SetString(aB1, u"=A1*2"_ustr);
    m_pDoc->SetString(aB2, u"=A2*2"_ustr);
    m_pDoc->SetString(aC1, u"=PY(\"result=len(data)+0\";B1:B2)"_ustr);
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    m_pDoc->InsertMatrixFormula(aD1.Col(), aD1.Row(), aD1.Col(), aD1.Row(), aMark,
                                u"=PY(\"result=len(data)+1\";A1:A2*2)"_ustr);
    m_pDoc->InsertMatrixFormula(aF1.Col(), aF1.Row(), aF1.Col(), aF1.Row(), aMark,
                                u"=PY(\"result=len(data)+2\";B1:B2*1)"_ustr);

    // Only A1 sends a request; C1, D1, and F1 are Busy.
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT(isBusyCell(*m_pDoc, aB1));
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(std::string("result=3"), aRequests.back().code);
    for (const ScAddress& rPos : { aC1, aD1, aF1 })
    {
        CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(rPos));
        CPPUNIT_ASSERT(isBusyCell(*m_pDoc, rPos));
    }

    // The result reaches B1 and the matrices; each call is made once, with 6 and 10.
    answerPython(aRequests.back(), 3.0);
    m_pDoc->CalcFormulaTree();
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(3, takePythonRequests(aRequests));
    for (const CollectedRequest& rRequest : aRequests)
    {
        assertDataGrid(rRequest.data, { { "6" }, { "10" } });
        answerPython(rRequest, 2.0);
    }

    // Each of the three takes its answer and is no longer Busy.
    m_pDoc->CalcFormulaTree();
    for (const ScAddress& rPos : { aC1, aD1, aF1 })
    {
        CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(rPos));
        CPPUNIT_ASSERT_EQUAL(2.0, m_pDoc->GetValue(rPos));
        CPPUNIT_ASSERT(!isBusyCell(*m_pDoc, rPos));
    }
    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeDerivedErrorInputSourceFails)
{
    // The wait ends with the source: a source that finishes with an error leaves a #VALUE! that
    // is data, and the call is made once with it as text.
    PythonComputeScope aScope;
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // A1 is pending, B1 is Busy while it waits, and C1 reads B1 as a one-cell range.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0), aB1(1, 0, 0), aC1(2, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result=3\")"_ustr);
    m_pDoc->SetString(aB1, u"=A1*2"_ustr);
    m_pDoc->SetString(aC1, u"=PY(\"result=len(data)\";B1:B1)"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(std::string("result=3"), aRequests.back().code);
    CPPUNIT_ASSERT_EQUAL(u"#BUSY!"_ustr, m_pDoc->GetString(aC1));

    // A1's code fails: B1 is now the error of a finished cell, and C1 sends it as text.
    tools::JsonWriter aWriter;
    aWriter.put("id", aRequests.back().id);
    aWriter.put("status", "error");
    aWriter.put("error", "boom");
    complete(aWriter.finishAndGetAsOString());
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT(!isBusyCell(*m_pDoc, aA1));
    aRequests.clear();
    CPPUNIT_ASSERT_EQUAL(1, takePythonRequests(aRequests));
    CPPUNIT_ASSERT_EQUAL(std::string("result=len(data)"), aRequests.back().code);
    assertDataGrid(aRequests.back().data, { { "#VALUE!" } });

    // C1 takes the answer.
    answerPython(aRequests.back(), 1.0);
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NONE, m_pDoc->GetErrCode(aC1));
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aC1));
    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeDerivedErrorInputDeletedRef)
{
    // A reference whose row was deleted is #REF!, and a =PY() cell that takes it in its range
    // gets the #REF! as text without waiting.
    PythonComputeScope aScope;
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;

    // B1 refers to A5, and row 5 is deleted, so B1 is #REF!. A =PY() cell then takes A5.
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA5(0, 4, 0), aB1(1, 0, 0), aC1(2, 0, 0);
    m_pDoc->SetValue(aA5, 1.0);
    m_pDoc->SetString(aB1, u"=A5*2"_ustr);
    m_pDoc->DeleteRow(ScRange(0, aA5.Row(), 0, m_pDoc->MaxCol(), aA5.Row(), 0));
    m_pDoc->SetString(aA5, u"=PY(\"result=3\")"_ustr);
    m_pDoc->SetString(aC1, u"=PY(\"result=len(data)\";B1:B1)"_ustr);

    // A5 and C1 each send a request; C1's carries the #REF! as text.
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoRef, m_pDoc->GetErrCode(aB1));
    CPPUNIT_ASSERT_EQUAL(2, takePythonRequests(aRequests));
    int nC1Requests = 0;
    for (const CollectedRequest& rRequest : aRequests)
    {
        if (rRequest.code == "result=len(data)")
        {
            ++nC1Requests;
            assertDataGrid(rRequest.data, { { "#REF!" } });
        }
    }
    CPPUNIT_ASSERT_EQUAL(1, nC1Requests);

    m_pDoc->DeleteTab(0);
}

// Error cases: circular references

// A =PY() cell referencing itself directly or in a range should fail with a circular or
// parameter error and send no request in either session mode.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSelfReferenceIsCircular)
{
    PythonComputeScope aScope;
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    std::vector<CollectedRequest> aRequests;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    const ScAddress aD1(3, 0, 0);
    const ScAddress aF1(5, 0, 0);
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    // Test isolated mode first, then document mode.
    for (const char* pSession : { "isolated", "document" })
    {
        setKitSession(pSession);
        m_pDoc->SetString(aA1, u"=PY(\"result=1\";A1)"_ustr);
        // The range argument covers the cell itself; the fill fails on its circular error
        // and Python is not called.
        m_pDoc->SetString(aD1, u"=PY(\"result=1\";D1:E2)"_ustr);
        // So does a matrix argument built from a range that covers the cell: the array formula
        // keeps F1:G2 a matrix, so its circular element reaches the matrix fill, which keeps the
        // error at the interpreter and never calls Python.
        m_pDoc->InsertMatrixFormula(aF1.Col(), aF1.Row(), aF1.Col(), aF1.Row(), aMark,
                                    u"=PY(\"result=1\";F1:G2*1)"_ustr);
        m_pDoc->CalcAll();
        CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
        CPPUNIT_ASSERT_EQUAL(FormulaError::CircularReference, m_pDoc->GetErrCode(aA1));
        CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalParameter, m_pDoc->GetErrCode(aD1));
        CPPUNIT_ASSERT_EQUAL(FormulaError::CircularReference, m_pDoc->GetErrCode(aF1));
        // Recalculating again should still send nothing.
        m_pDoc->CalcAll();
        CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    }
    m_pDoc->DeleteTab(0);
}

// With iterative calculation enabled, self-referencing =PY() cells should finish
// without queueing requests indefinitely.
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeSelfReferenceIterationSettles)
{
    PythonComputeScope aScope;
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    ScDocOptions aDocOpts = m_pDoc->GetDocOptions();
    aDocOpts.SetIter(true);
    m_pDoc->SetDocOptions(aDocOpts);
    std::vector<CollectedRequest> aRequests;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    m_pDoc->SetString(ScAddress(0, 0, 0), u"=PY(\"result=1\";A1)"_ustr);
    m_pDoc->SetString(ScAddress(3, 0, 0), u"=PY(\"result=1\";D1:E2)"_ustr);
    m_pDoc->CalcAll();
    // Initial request count depends on iteration order. Expect at least one.
    CPPUNIT_ASSERT(takePythonRequests(aRequests) >= 1);
    // Answer queued requests and recalculate until a round sends nothing.
    for (int nRound = 0; nRound < 8 && !aRequests.empty(); ++nRound)
    {
        for (const CollectedRequest& rRequest : aRequests)
            answerPython(rRequest, 1.0);
        aRequests.clear();
        m_pDoc->CalcFormulaTree();
        takePythonRequests(aRequests);
    }
    CPPUNIT_ASSERT(aRequests.empty());
    m_pDoc->DeleteTab(0);
    aDocOpts.SetIter(false);
    m_pDoc->SetDocOptions(aDocOpts);
}

// Error cases: image errors
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeImageAndErrorInRange)
{
    // The error cell counts as text, so only the image fails the fill and the range error is
    // IllegalParameter.
    KitBrokers aKitBrokers;
    ResetAddIn aReset;

    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0), aA2(0, 1, 0), aB1(1, 0, 0);
    enterImageCell(*m_pDoc, aA1);
    m_pDoc->SetString(aA2, u"=1/0"_ustr);
    m_pDoc->SetString(aB1, u"=PY(\"result=1\";A1:A2)"_ustr);
    m_pDoc->CalcAll();

    CPPUNIT_ASSERT_EQUAL(FormulaError::IllegalParameter, m_pDoc->GetErrCode(aB1));
    std::string aLast;
    CPPUNIT_ASSERT_EQUAL(0, takeRequests(aLast));

    m_pDoc->DeleteTab(0);
}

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

namespace
{
// The error reply to the request aId: an error of the user's code, or with bTransient an error of
// coolwsd; with the traceback aTraceback unless it is empty.
OString errorReply(std::string_view aId, std::string_view aError, bool bTransient,
                   std::string_view aTraceback = {})
{
    tools::JsonWriter aWriter;
    aWriter.put("id", aId);
    aWriter.put("status", "error");
    aWriter.put("error", aError);
    if (!aTraceback.empty())
        aWriter.put("traceback", aTraceback);
    if (bTransient)
        aWriter.put("transient", true);
    return aWriter.finishAndGetAsOString();
}

/// Takes the one queued request and answers it with the error aError of the user's code, and the
/// traceback aTraceback unless it is empty.
void completeError(std::string_view aError, std::string_view aTraceback = {})
{
    complete(errorReply(takeOneRequestId(), aError, false, aTraceback));
}

/// Takes the queued requests, answers each with the error of the user's code paired with its
/// code, and recalculates rDoc, until no cell sends another request. Each cell sends its own
/// request, so cells with the same code each send one. Fails if a code has no pair, or if
/// requests still come after a few rounds.
void completeEachError(ScDocument& rDoc,
                       std::initializer_list<std::pair<std::string_view, std::string_view>> aErrors)
{
    for (int nRound = 0;; ++nRound)
    {
        std::vector<CollectedRequest> aRequests;
        if (takePythonRequests(aRequests) == 0)
            return;
        CPPUNIT_ASSERT_LESS(4, nRound);
        for (const CollectedRequest& rRequest : aRequests)
        {
            const auto it = std::find_if(
                aErrors.begin(), aErrors.end(),
                [&rRequest](const auto& rPair) { return rRequest.code == rPair.first; });
            CPPUNIT_ASSERT_MESSAGE(rRequest.code, it != aErrors.end());
            complete(errorReply(rRequest.id, it->second, false));
        }
        rDoc.CalcAll();
    }
}

/// The reason the =PY() call of the cell at rPos gave for its error, or empty if it keeps none.
OUString pythonReasonAt(const ScDocument& rDoc, const ScAddress& rPos)
{
    const ScFormulaCell* pCell = rDoc.GetFormulaCell(rPos);
    const auto& rDetails = rDoc.GetAddInResultDetails();
    const auto it = pCell ? rDetails.find(pCell) : rDetails.end();
    return it == rDetails.end() ? OUString() : it->second.aReason;
}
}

// Error cases: error detail and recalculation
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetail)
{
    // A failed call keeps the reason the service gave beside the cell, which stays #VALUE!.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    // The call is pending, so the cell keeps no reason yet.
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result = 1/0\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    // The service's error arrives with a traceback.
    completeError("ZeroDivisionError: division by zero", "Traceback\nZeroDivisionError");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT_EQUAL(u"ZeroDivisionError: division by zero"_ustr, pythonReasonAt(*m_pDoc, aA1));
    // The traceback of the reply stays beside the reason, as its details, with the error the cell
    // shows.
    const ScAddInResultDetail& rKept
        = m_pDoc->GetAddInResultDetails().at(m_pDoc->GetFormulaCell(aA1));
    CPPUNIT_ASSERT_EQUAL(u"Traceback\nZeroDivisionError"_ustr, rKept.aDetails);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, rKept.nError);
    CPPUNIT_ASSERT(rKept.aOutput.isEmpty());

    // A recalculation of the same result keeps it.
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"ZeroDivisionError: division by zero"_ustr, pythonReasonAt(*m_pDoc, aA1));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailRefusedRequest)
{
    // A request the AddIn refuses gives the AddIn's own reason.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    // The code is 10 bytes, over a cap of 8.
    pythoncompute_set_max_payload_bytes(8);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result = 2\")"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA1));
    const OUString aRefused = pythonReasonAt(*m_pDoc, aA1);
    CPPUNIT_ASSERT(!aRefused.isEmpty());

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailCellError)
{
    // The cell keeps the reason only while it shows the error the failed call gave.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);

    // IFERROR makes a value of the failure.
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=IFERROR(PY(\"fail_e\");0)"_ustr);
    m_pDoc->CalcAll();
    completeError("e failed");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(0.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    // A later error of the formula's own is not the call's.
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA2, u"=IFERROR(PY(\"fail_f\");0)+NA()"_ustr);
    m_pDoc->CalcAll();
    completeError("f failed");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NotAvailable, m_pDoc->GetErrCode(aA2));
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailMarksChanged)
{
    // A recalculation that changes the reason of a failed call marks the cell changed, which
    // refreshes the views whose cursor is on it.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    // A cap of 8 refuses the call of A1, and the reason names the cap.
    const ScAddress aA1(0, 0, 0);
    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetValue(aC1, 1.0);
    pythoncompute_set_max_payload_bytes(8);
    m_pDoc->SetString(aA1, u"=PY(\"result = 2\";C1)"_ustr);
    m_pDoc->CalcAll();
    ScFormulaCell* pCell = m_pDoc->GetFormulaCell(aA1);
    CPPUNIT_ASSERT(pCell);
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));
    const OUString aReason8 = pythonReasonAt(*m_pDoc, aA1);
    CPPUNIT_ASSERT(!aReason8.isEmpty());

    // With a cap of 7 and a new value in C1, the same cell calls again and is refused again: the
    // error stays #VALUE!, and the reason, which names the new cap, changes.
    pCell->SetChanged(false);
    pythoncompute_set_max_payload_bytes(7);
    m_pDoc->SetValue(aC1, 2.0);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(pCell, m_pDoc->GetFormulaCell(aA1));
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));
    const OUString aReason7 = pythonReasonAt(*m_pDoc, aA1);
    CPPUNIT_ASSERT(!aReason7.isEmpty());
    CPPUNIT_ASSERT(aReason7 != aReason8);
    CPPUNIT_ASSERT(pCell->IsChanged());

    // The same reason again is no change of what the cell keeps.
    CPPUNIT_ASSERT(
        !m_pDoc->SetAddInResultDetail(*pCell, m_pDoc->GetAddInResultDetails().at(pCell)));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailWaitsForRerun)
{
    // Shared session: a recalculation runs a failed call again. The reason of a rerun the AddIn
    // refuses at once comes with the error the listener is told at the kit's next drain, not
    // with the error of the run before, which the cell shows until then.
    PythonComputeScope aScope;
    setKitSession("document");
    addPythonSharedSessionProperty(*m_xDocShell);
    sc::AutoCalcSwitch aACSwitch(*m_pDoc, true);
    m_pDoc->InsertTab(0, u"Py"_ustr);
    // The first run fails, and the arrival's recalculation gives the cell its reason.
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"result = x\")"_ustr);
    m_pDoc->CalcAll();
    completeError("NameError");
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT_EQUAL(u"NameError"_ustr, pythonReasonAt(*m_pDoc, aA1));

    // The code is 10 bytes, so a cap of 8 refuses the rerun this recalculation starts. The cell
    // still shows the first run's error, which no longer has a reason.
    pythoncompute_set_max_payload_bytes(8);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));
    CPPUNIT_ASSERT(pythonReasonAt(*m_pDoc, aA1).isEmpty());

    // The kit's drain finds no request, since the AddIn refused the rerun without queuing it, and
    // tells the listener the refusal; the recalculation that follows gives the refusal's reason.
    std::vector<CollectedRequest> aRequests;
    CPPUNIT_ASSERT_EQUAL(0, takePythonRequests(aRequests));
    m_pDoc->CalcFormulaTree();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA1));
    const OUString aReason = pythonReasonAt(*m_pDoc, aA1);
    CPPUNIT_ASSERT(!aReason.isEmpty());
    CPPUNIT_ASSERT(aReason != u"NameError"_ustr);

    m_pDoc->DeleteTab(0);
}

// Error cases: formula composition and names
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailErrorArgument)
{
    // The cell keeps a reason only when the call ran: an error argument stops it before it runs.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    // A1 calls the service with C1 and fails.
    const ScAddress aA1(0, 0, 0);
    const ScAddress aC1(2, 0, 0);
    m_pDoc->SetValue(aC1, 1.0);
    m_pDoc->SetString(aA1, u"=PY(\"result = 1/0\";C1)"_ustr);
    m_pDoc->CalcAll();
    completeError("ZeroDivisionError: division by zero");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"ZeroDivisionError: division by zero"_ustr, pythonReasonAt(*m_pDoc, aA1));

    // An error in C1: the same cell shows an error, and keeps no reason.
    ScFormulaCell* pCell = m_pDoc->GetFormulaCell(aA1);
    m_pDoc->SetString(aC1, u"=1/0"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(pCell, m_pDoc->GetFormulaCell(aA1));
    CPPUNIT_ASSERT(m_pDoc->GetErrCode(aA1) != FormulaError::NONE);
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    // The arguments of the failed call come back: the AddIn's cache answers them with the same
    // failure, and the reason returns.
    m_pDoc->SetValue(aC1, 1.0);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"ZeroDivisionError: division by zero"_ustr, pythonReasonAt(*m_pDoc, aA1));

    // New code that succeeds leaves no reason, neither while it is pending nor once it is done.
    m_pDoc->SetString(aA1, u"=PY(\"result = 1\";C1)"_ustr);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());
    completeOk(1.0);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailBranchNotReached)
{
    // The reason follows the PY() calls the last interpret reached: a branch IF does not take
    // gives none.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    // D1 makes A1 take the branch that calls the service, which fails.
    const ScAddress aA1(0, 0, 0);
    const ScAddress aD1(3, 0, 0);
    m_pDoc->SetValue(aD1, 1.0);
    m_pDoc->SetString(aA1, u"=IF(D1;PY(\"fail_if\");1)"_ustr);
    m_pDoc->CalcAll();
    completeError("if failed");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"if failed"_ustr, pythonReasonAt(*m_pDoc, aA1));

    // The other branch calls nothing, so the cell drops the reason.
    m_pDoc->SetValue(aD1, 0.0);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailIfError)
{
    // Of several failed calls in one formula, the cell keeps the reason of the last one whose
    // error it shows; IFERROR drops those of the calls in the argument it replaces.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);

    // The second call is not sent while the first is pending, and does not run once the first
    // has failed, so the reason is the first's.
    const ScAddress aA2(0, 1, 0);
    m_pDoc->SetString(aA2, u"=PY(\"fail_a\")+PY(\"fail_b\")"_ustr);
    m_pDoc->CalcAll();
    completeError("a failed");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA2));
    CPPUNIT_ASSERT_EQUAL(u"a failed"_ustr, pythonReasonAt(*m_pDoc, aA2));

    // A failure IFERROR hides is followed by the one the cell shows.
    const ScAddress aA3(0, 2, 0);
    m_pDoc->SetString(aA3, u"=IFERROR(PY(\"fail_c\");0)+PY(\"fail_d\")"_ustr);
    m_pDoc->CalcAll();
    completeEachError(*m_pDoc, { { "fail_c", "c failed" }, { "fail_d", "d failed" } });
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA3));
    CPPUNIT_ASSERT_EQUAL(u"d failed"_ustr, pythonReasonAt(*m_pDoc, aA3));

    // The call whose error the cell shows gives the reason, before or after the one IFERROR
    // replaces, also once an operator has taken its error.
    const ScAddress aA4(0, 3, 0);
    const ScAddress aA5(0, 4, 0);
    const ScAddress aA6(0, 5, 0);
    m_pDoc->SetString(aA4, u"=PY(\"fail_g\")+IFERROR(PY(\"fail_h\");0)"_ustr);
    m_pDoc->SetString(aA5, u"=IFERROR(PY(\"fail_h\");0)+PY(\"fail_g\")"_ustr);
    m_pDoc->SetString(aA6, u"=1+PY(\"fail_g\")+IFERROR(1/0;0)"_ustr);
    m_pDoc->CalcAll();
    completeEachError(*m_pDoc, { { "fail_g", "g failed" }, { "fail_h", "h failed" } });
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA4));
    CPPUNIT_ASSERT_EQUAL(u"g failed"_ustr, pythonReasonAt(*m_pDoc, aA4));
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA5));
    CPPUNIT_ASSERT_EQUAL(u"g failed"_ustr, pythonReasonAt(*m_pDoc, aA5));
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA6));
    CPPUNIT_ASSERT_EQUAL(u"g failed"_ustr, pythonReasonAt(*m_pDoc, aA6));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailLet)
{
    // A call inside a LET or LAMBDA body, also of a LAMBDA held in another cell, gives the cell
    // that evaluates it the reason.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=LET(f;LAMBDA(x;PY(x));f(\"fail_let\"))"_ustr);
    m_pDoc->CalcAll();
    completeError("let failed");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT_EQUAL(u"let failed"_ustr, pythonReasonAt(*m_pDoc, aA1));

    // A2 holds the LAMBDA and B2 calls it: B2 keeps the reason, and A2, which calls nothing,
    // none.
    const ScAddress aA2(0, 1, 0);
    const ScAddress aB2(1, 1, 0);
    m_pDoc->SetString(aA2, u"=LAMBDA(x;PY(x))"_ustr);
    m_pDoc->SetString(aB2, u"=A2(\"fail_lambda\")"_ustr);
    m_pDoc->CalcAll();
    completeError("lambda failed");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aB2));
    CPPUNIT_ASSERT_EQUAL(u"lambda failed"_ustr, pythonReasonAt(*m_pDoc, aB2));
    CPPUNIT_ASSERT(pythonReasonAt(*m_pDoc, aA2).isEmpty());

    // A LAMBDA call that IFERROR replaces gives no reason, before or after the one that shows.
    const ScAddress aA3(0, 2, 0);
    const ScAddress aA4(0, 3, 0);
    m_pDoc->SetString(aA3, u"=A2(\"fail_m\")+IFERROR(A2(\"fail_n\");0)"_ustr);
    m_pDoc->SetString(aA4, u"=IFERROR(A2(\"fail_n\");0)+A2(\"fail_m\")"_ustr);
    m_pDoc->CalcAll();
    completeEachError(*m_pDoc, { { "fail_m", "m failed" }, { "fail_n", "n failed" } });
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA3));
    CPPUNIT_ASSERT_EQUAL(u"m failed"_ustr, pythonReasonAt(*m_pDoc, aA3));
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA4));
    CPPUNIT_ASSERT_EQUAL(u"m failed"_ustr, pythonReasonAt(*m_pDoc, aA4));

    // A binding the body absorbs keeps its reason for the error the body then shows itself.
    // The #VALUE! constant is the call's error, NoValue, and comes from no PY() call.
    const ScAddress aA5(0, 4, 0);
    m_pDoc->SetString(aA5, u"=LET(x;PY(\"fail_bound\");IFERROR(x;0)+#VALUE!)"_ustr);
    m_pDoc->CalcAll();
    completeError("bound failed");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(FormulaError::NoValue, m_pDoc->GetErrCode(aA5));
    CPPUNIT_ASSERT_EQUAL(u"bound failed"_ustr, pythonReasonAt(*m_pDoc, aA5));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailNameRedefined)
{
    // A named expression that is redefined without PY() recompiles its cells in place; their next
    // interpret drops the reason.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    CPPUNIT_ASSERT(m_pDoc->GetRangeName().insert(
        std::make_unique<ScRangeData>(*m_pDoc, u"PYNAME"_ustr, u"PY(\"fail_name\")"_ustr)));
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PYNAME"_ustr);
    m_pDoc->CalcAll();
    completeError("name failed");
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(u"name failed"_ustr, pythonReasonAt(*m_pDoc, aA1));

    // PYNAME becomes 1 through the Manage Names path, which recompiles A1 without a new cell.
    std::map<OUString, ScRangeName> aNewNames;
    aNewNames[STR_GLOBAL_RANGE_NAME].insert(
        std::make_unique<ScRangeData>(*m_pDoc, u"PYNAME"_ustr, u"1"_ustr));
    m_xDocShell->GetDocFunc().ModifyAllRangeNames(aNewNames);
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT_EQUAL(1.0, m_pDoc->GetValue(aA1));
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    m_pDoc->DeleteTab(0);
}

namespace
{
// Recalculates rDoc, answers the one call that sends with an error and a traceback, and
// recalculates again. The cache key holds the calling cell, so a moved or pasted cell calls again.
void answerFailedCall(ScDocument& rDoc)
{
    rDoc.CalcAll();
    completeError("follow failed", "tb\nline");
    rDoc.CalcAll();
}

// Calls the service from rPos and answers with an error and a traceback, which the cell keeps.
void keepFailedCall(ScDocument& rDoc, const ScAddress& rPos)
{
    rDoc.SetString(rPos, u"=PY(\"follow\")"_ustr);
    answerFailedCall(rDoc);
}

// Whether the cell at rPos keeps the reason, the traceback and the error keepFailedCall gives.
bool keepsError(const ScDocument& rDoc, const ScAddress& rPos)
{
    const ScFormulaCell* pCell = rDoc.GetFormulaCell(rPos);
    const auto& rDetails = rDoc.GetAddInResultDetails();
    const auto it = pCell ? rDetails.find(pCell) : rDetails.end();
    return it != rDetails.end()
           && it->second
                  == ScAddInResultDetail{ u"follow failed"_ustr, u"tb\nline"_ustr,
                                          FormulaError::NoValue, OUString() };
}
}

// Error cases: clipboard, sheet operations, and undo
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailFollowsCellToClipboard)
{
    // The clipboard and the pasted cell keep the reason, also once the pasted cell's
    // recalculation has run its call again and failed the same way.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"S0"_ustr);
    const ScAddress aB2(1, 1, 0);
    keepFailedCall(*m_pDoc, aB2);
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aB2));

    // Copy B2 to the clipboard.
    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    ScDocument aClipDoc(SCDOCMODE_CLIP);
    m_pDoc->CopyToClip(ScClipParam(ScRange(aB2), false), &aClipDoc, &aMark, false, true);
    CPPUNIT_ASSERT(keepsError(aClipDoc, aB2));

    // Paste it to E2.
    const ScAddress aE2(4, 1, 0);
    aMark.SetMarkArea(ScRange(aE2));
    m_pDoc->CopyFromClip(ScRange(aE2), aMark, InsertDeleteFlags::ALL, nullptr, &aClipDoc);
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aE2));
    answerFailedCall(*m_pDoc);
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aE2));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailSurvivesDeleteContentsUndo)
{
    // Delete Contents removes the reason, and its undo brings it back.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"S0"_ustr);
    const ScAddress aB2(1, 1, 0);
    keepFailedCall(*m_pDoc, aB2);
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aB2));

    ScMarkData aMark(m_pDoc->GetSheetLimits());
    aMark.SelectOneTable(0);
    aMark.SetMarkArea(ScRange(aB2));
    CPPUNIT_ASSERT(
        m_xDocShell->GetDocFunc().DeleteContents(aMark, InsertDeleteFlags::CONTENTS, true, false));
    CPPUNIT_ASSERT(m_pDoc->GetAddInResultDetails().empty());

    // The undo document's clone of the cell carries the reason back.
    m_xDocShell->GetUndoManager()->Undo();
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aB2));
    m_pDoc->CalcAll();
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aB2));

    m_pDoc->DeleteTab(0);
}

CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailFollowsRowInsertAndSort)
{
    // A row inserted above, a sort, and a sheet inserted before move the cell, and the reason
    // with it. The moved cell's recalculation runs its call again.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"S0"_ustr);
    const ScAddress aB2(1, 1, 0);
    keepFailedCall(*m_pDoc, aB2);

    // A row inserted above moves B2 to B3.
    CPPUNIT_ASSERT(m_pDoc->InsertRow(ScRange(0, 0, 0, m_pDoc->MaxCol(), 0, 0)));
    const ScAddress aB3(1, 2, 0);
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aB3));

    // Sorting B3:C4 by C puts the row of C4 = 1 first, so the cell moves to B4 and B3 is 5.
    const ScAddress aC3(2, 2, 0);
    const ScAddress aB4(1, 3, 0);
    const ScAddress aC4(2, 3, 0);
    m_pDoc->SetValue(aC3, 2.0);
    m_pDoc->SetValue(aB4, 5.0);
    m_pDoc->SetValue(aC4, 1.0);
    ScSortParam aSortData;
    aSortData.nCol1 = 1;
    aSortData.nCol2 = 2;
    aSortData.nRow1 = 2;
    aSortData.nRow2 = 3;
    aSortData.maKeyState[0].bDoSort = true;
    aSortData.maKeyState[0].nField = 2;
    aSortData.maKeyState[0].bAscending = true;
    m_pDoc->Sort(0, aSortData, false, true, nullptr, nullptr);
    CPPUNIT_ASSERT_EQUAL(5.0, m_pDoc->GetValue(aB3));
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aB4));
    answerFailedCall(*m_pDoc);
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aB4));

    // A sheet inserted before moves B4 to the next sheet, and the reason with it.
    m_pDoc->InsertTab(0, u"New"_ustr);
    const ScAddress aNextB4(1, 3, 1);
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aNextB4));
    answerFailedCall(*m_pDoc);
    CPPUNIT_ASSERT(keepsError(*m_pDoc, aNextB4));

    m_pDoc->DeleteTab(1);
    m_pDoc->DeleteTab(0);
}

// Error cases: unpaired UTF-16 surrogates
CPPUNIT_TEST_FIXTURE(PythonComputeTest, testPythonComputeErrorDetailUnpairedSurrogate)
{
    // A formula literal with a lone high surrogate is refused by the AddIn with a detail reason.
    PythonComputeScope aScope;
    m_pDoc->InsertTab(0, u"Py"_ustr);
    const ScAddress aA1(0, 0, 0);
    m_pDoc->SetString(aA1, u"=PY(\"x='\xD83D'\")"_ustr);
    m_pDoc->CalcAll();
    // No request is queued, so the cell is finished at once rather than #BUSY!.
    CPPUNIT_ASSERT_EQUAL(0, pythoncompute_queued_count_for_tests());
    CPPUNIT_ASSERT_EQUAL(u"#VALUE!"_ustr, m_pDoc->GetString(aA1));
    CPPUNIT_ASSERT(!pythonReasonAt(*m_pDoc, aA1).isEmpty());

    m_pDoc->DeleteTab(0);
}

CPPUNIT_PLUGIN_IMPLEMENT();

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
