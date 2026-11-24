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

#include "bridge.h"
#include "bridge.hxx"
#include "anyjson.hxx"
#include "volatile.hxx"

#include <comphelper/hash.hxx>
#include <rtl/ref.hxx>
#include <rtl/string.hxx>
#include <rtl/ustring.hxx>
#include <sal/log.hxx>
#include <tools/link.hxx>
#include <unotools/weakref.hxx>
#include <vcl/svapp.hxx>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <list>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace css;
using namespace cpo;
using namespace co::pythoncompute;

// The kit mirrors this struct as ComputeRequest in Online's kit/PythonComputeEmitter.cpp.
static_assert(sizeof(pythoncompute_request) == 7 * sizeof(const char*) + 2 * sizeof(int32_t),
              "pythoncompute_request must match ComputeRequest in the kit");
static_assert(offsetof(pythoncompute_request, id) == 0,
              "pythoncompute_request::id must match the kit's ComputeRequest");
static_assert(offsetof(pythoncompute_request, idLen) == 1 * sizeof(const char*),
              "pythoncompute_request::idLen must match the kit's ComputeRequest");
static_assert(offsetof(pythoncompute_request, code) == 2 * sizeof(const char*),
              "pythoncompute_request::code must match the kit's ComputeRequest");
static_assert(offsetof(pythoncompute_request, codeLen) == 3 * sizeof(const char*),
              "pythoncompute_request::codeLen must match the kit's ComputeRequest");
static_assert(offsetof(pythoncompute_request, data) == 4 * sizeof(const char*),
              "pythoncompute_request::data must match the kit's ComputeRequest");
static_assert(offsetof(pythoncompute_request, dataLen) == 5 * sizeof(const char*),
              "pythoncompute_request::dataLen must match the kit's ComputeRequest");
static_assert(offsetof(pythoncompute_request, shared) == 5 * sizeof(const char*) + sizeof(int32_t),
              "pythoncompute_request::shared must match the kit's ComputeRequest");
static_assert(offsetof(pythoncompute_request, initScript)
                  == 5 * sizeof(const char*) + 2 * sizeof(int32_t),
              "pythoncompute_request::initScript must match the kit's ComputeRequest");
static_assert(offsetof(pythoncompute_request, initScriptLen)
                  == 6 * sizeof(const char*) + 2 * sizeof(int32_t),
              "pythoncompute_request::initScriptLen must match the kit's ComputeRequest");

namespace
{
using Clock = std::chrono::steady_clock;
using VolRef = rtl::Reference<PythonComputeVolatileResult>;

// Minimum time a transient error stays shown before a recalc may resend the request.
// Avoids a finish -> modified -> recalc -> request storm.
constexpr sal_Int32 kRetryAfterMs = 30000;
// Hand-off budget in units of max_payload_bytes, counting code, init script, data, and overhead
// per request. Excess requests wait as #BUSY! without failing and drain as results arrive. The
// first request always goes.
constexpr sal_Int64 kHandedOffPayloads = 16;
// Kit memory backstop (units of max_payload_bytes, floored at kMinHeldBytes) for all pending
// requests, waiting or handed off, counting code, init script, data, and overhead. Past it, new
// requests return a transient error (retried after kRetryAfterMs). The sole pending request is
// never refused.
constexpr sal_Int64 kHeldPayloads = 4 * kHandedOffPayloads;
constexpr sal_Int64 kMinHeldBytes = sal_Int64(1) << 30;
/** Default for security.python_compute.max_payload_bytes; the kit passes the real value. */
constexpr sal_Int64 kDefaultMaxPayloadBytes = 16 * 1024 * 1024;

/** Cap on a document's PythonInitScript, in UTF-8 bytes of the script text. It is independent of
 *  max_payload_bytes: an oversized script is a document error, not a request that is temporarily
 *  too large. */
constexpr sal_Int32 kMaxInitScriptBytes = 65536;

struct CacheEntry
{
    enum class State
    {
        Pending,
        Ok,
        Error,
        Rerun ///< rerun on next call (hard recalc, repeat claim on Ok, or session reset)
    };
    unotools::WeakReference<PythonComputeVolatileResult> xVolatile;
    State eState = State::Pending;
    sal_Int16 nSheet = -1;
    // Hard recalc or session reset arrived while pending. Finishes as Rerun.
    bool bRerunWhenDone = false;
    Clock::time_point aErrorAt; ///< when the transient error came; retry after nRetryAfterMs
    // Shared session: set when startCompute returns this Ok result, cleared on claim.
    bool bClaimable = false;
    // Shared session: request ran in the shared namespace and reruns on session reset.
    bool bShared = false;
    // Shared session: cell already claimed this finished result. Cleared on rerun.
    bool bClaimed = false;
};

struct DeferredNotify
{
    VolRef xVolatile;
    sal_uInt64 nGeneration = 0;
};

struct PendingEntry
{
    VolRef xVolatile;
    std::string cacheKey;
    sal_Int64 nBytes = 0; ///< code, init script and data bytes plus kRequestOverheadBytes
    bool bHandedOff = false; ///< the kit holds it (counted in nHandedOffBytes)
};

struct OutItem
{
    OUString idKey;
    std::string code; // UTF-8
    std::string initScript; // UTF-8, empty when the document has none
    std::string data; // JSON, empty when call has no data
    bool bShared = false; // asks for the document's shared session
};

/** All AddIn state. Guarded by SolarMutex only. Heap allocated and never deleted, so no UNO
 *  reference is destroyed after DeInitVCL at process exit. */
struct BridgeState
{
    std::unordered_map<OUString, PendingEntry> aPending; // key: request id
    std::unordered_map<std::string, CacheEntry> aCache; // key: makeCacheKey
    std::list<OutItem> aOutbox; // not yet handed to the kit; a list so requeueing cannot throw
    std::vector<DeferredNotify> aDeferredNotify;
    ImplSVEvent* pDeferredNotifyEvent = nullptr;
    pythoncompute_wakeup_fn pWakeup = nullptr;
    size_t nPruneAt = 1; ///< cache size of the next prune (doubles: amortized O(1))
    sal_uInt64 nRequestSeq = 0;
    sal_Int32 nRetryAfterMs = kRetryAfterMs;
    sal_Int64 nMinHeldBytes = kMinHeldBytes;
    sal_Int64 nMaxPayloadBytes = kDefaultMaxPayloadBytes;
    sal_Int64 nHeldBytes = 0; ///< sum of aPending nBytes
    sal_Int64 nHandedOffBytes = 0; ///< sum of aPending nBytes with bHandedOff
    // Pending one-shot session_reset signal from a completed reply.
    bool bSessionResetPending = false;
    // Guards against cascading session_reset triggers until idle for nRetryAfterMs.
    bool bHasSessionReset = false;
    Clock::time_point aLastReply; ///< timestamp of the last reply to a pending request
};

BridgeState& state()
{
    static BridgeState* const pState = new BridgeState;
    return *pState;
}

/** nPayloads x max_payload_bytes, saturating. */
sal_Int64 payloadBudget(const BridgeState& s, sal_Int64 nPayloads)
{
    if (s.nMaxPayloadBytes > std::numeric_limits<sal_Int64>::max() / nPayloads)
        return std::numeric_limits<sal_Int64>::max();
    return s.nMaxPayloadBytes * nPayloads;
}

// Hash fixed-width rCell coordinates, then initScript prefixed with its length, then any
// oSurrogate (a flag byte, then its length-prefixed argument code units and its UTF-16 code
// unit), then code and dataJson each prefixed with its length, then a bShared byte. No field
// boundary can collide, even with embedded NUL bytes.
std::string makeCacheKey(const css::table::CellAddress& rCell, std::string_view code,
                         std::string_view initScript, std::string_view dataJson, bool bShared,
                         const std::optional<UnpairedSurrogate>& oSurrogate)
{
    comphelper::Hash aHash(comphelper::HashType::SHA256);
    const sal_Int32 aCoords[3] = { rCell.Sheet, rCell.Column, rCell.Row };
    aHash.update(aCoords, sizeof(aCoords));
    const auto updateField = [&aHash](std::string_view s) {
        const sal_uInt64 nLen = s.size();
        aHash.update(&nLen, sizeof(nLen));
        aHash.update(s.data(), s.size());
    };
    updateField(initScript);
    const sal_uInt8 nSurrogate = oSurrogate ? 1 : 0;
    aHash.update(&nSurrogate, sizeof(nSurrogate));
    if (oSurrogate)
    {
        const sal_uInt64 nArgLen = oSurrogate->argument.size();
        aHash.update(&nArgLen, sizeof(nArgLen));
        aHash.update(oSurrogate->argument.data(),
                     oSurrogate->argument.size() * sizeof(sal_Unicode));
        aHash.update(&oSurrogate->unit, sizeof(oSurrogate->unit));
    }
    updateField(code);
    updateField(dataJson);
    const sal_uInt8 nShared = bShared ? 1 : 0;
    aHash.update(&nShared, sizeof(nShared));
    return comphelper::hashToString(aHash.finalize());
}

// Notify listeners of reused volatiles in rNotify and clear rNotify. Acquires SolarMutex.
void notifyRestarted(std::vector<DeferredNotify>& rNotify)
{
    if (rNotify.empty())
        return;
    SolarMutexGuard aSolar; // keep SolarMutex held while dropping references
    for (const DeferredNotify& rItem : rNotify)
    {
        if (!rItem.xVolatile.is())
            continue;
        try
        {
            rItem.xVolatile->notifyIfGeneration(rItem.nGeneration);
        }
        catch (...)
        {
            SAL_WARN("scaddins.pythoncompute", "notifyRestarted: exception");
        }
    }
    rNotify.clear();
}

void notifyDeferred(void*, void*)
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    s.pDeferredNotifyEvent = nullptr;
    std::vector<DeferredNotify> aNotify;
    aNotify.swap(s.aDeferredNotify);
    notifyRestarted(aNotify);
}

// Append a slot to aDeferredNotify and post one user event. Return nullptr if VCL cannot post
// user events, including during shutdown.
DeferredNotify* queueDeferredNotifySlot(BridgeState& s, const VolRef& xVol)
{
    if (!s.pDeferredNotifyEvent)
        s.pDeferredNotifyEvent
            = Application::PostUserEvent(LINK_NONMEMBER(nullptr, notifyDeferred));
    if (!s.pDeferredNotifyEvent)
        return nullptr;
    s.aDeferredNotify.push_back(DeferredNotify{ xVol, 0 });
    return &s.aDeferredNotify.back();
}

/** The error detail reason for an unpaired UTF-16 surrogate in a request. */
OUString formatUnpairedSurrogateReason(const UnpairedSurrogate& rSurrogate)
{
    return OUString::Concat(rSurrogate.argument) + " holds an unpaired UTF-16 surrogate (U+"
           + OUString::number(rSurrogate.unit, 16).toAsciiUpperCase()
           + "), which is not a character";
}

/** A detail with the reason rReason and the details rDetails, and no output. */
org::collaboraoffice::sheet::VolatileResultDetail makeDetail(const OUString& rReason,
                                                             const OUString& rDetails = OUString())
{
    return { rReason, rDetails, OUString() };
}

void finishQuietly(const VolRef& xVol, const cpo::uno::Any& rValue,
                   const org::collaboraoffice::sheet::VolatileResultDetail& rDetail = {})
{
    if (!xVol.is())
        return;
    try
    {
        xVol->finish(rValue, rDetail);
    }
    catch (...)
    {
        SAL_WARN("scaddins.pythoncompute", "finish: exception");
    }
}

/** Marks the cache entry of a pending request. A pending entry's key is never reused: its
 *  volatile cannot lapse (aPending holds it) and its state is not Error. */
void markCacheEntry(BridgeState& s, const std::string& cacheKey, CacheEntry::State eDoneState)
{
    auto it = s.aCache.find(cacheKey);
    if (it == s.aCache.end())
        return;
    if (it->second.bRerunWhenDone)
    {
        it->second.bRerunWhenDone = false;
        it->second.eState = CacheEntry::State::Rerun;
    }
    else if (eDoneState == CacheEntry::State::Error)
    {
        it->second.eState = CacheEntry::State::Error;
        it->second.aErrorAt = Clock::now();
    }
    else
        it->second.eState = CacheEntry::State::Ok;
}

void removeFromOutbox(BridgeState& s, std::u16string_view idKey)
{
    for (auto it = s.aOutbox.begin(); it != s.aOutbox.end(); ++it)
    {
        if (it->idKey == idKey)
        {
            s.aOutbox.erase(it);
            return;
        }
    }
}

/** Erases a pending entry, its outbox item and its share of the hand-off budget. */
void erasePending(BridgeState& s, std::unordered_map<OUString, PendingEntry>::iterator it)
{
    s.nHeldBytes -= it->second.nBytes;
    if (it->second.bHandedOff)
        s.nHandedOffBytes -= it->second.nBytes;
    else
        removeFromOutbox(s, it->first); // only a waiting request is still in the outbox
    s.aPending.erase(it);
}

// Dead keys of changed inputs are never looked up: sweep each doubling (amortized O(1), no knob).
void pruneCache(BridgeState& s)
{
    if (s.aCache.size() < s.nPruneAt)
        return;
    for (auto it = s.aCache.begin(); it != s.aCache.end();)
    {
        if (it->second.xVolatile.get().is())
            ++it;
        else
            it = s.aCache.erase(it);
    }
    s.nPruneAt = std::max<size_t>(1, 2 * s.aCache.size());
}

// Ask the kit to drain the outbox and the deferred notifications. Never coalesce wakeups: a
// drain during load or background save takes nothing and a flag would drop later wakeups.
// Without a poll, the kit drains after load.
void wake(BridgeState& s)
{
    if (!s.pWakeup || (s.aOutbox.empty() && s.aDeferredNotify.empty()))
        return;
    try
    {
        s.pWakeup();
    }
    catch (...)
    {
        SAL_WARN("scaddins.pythoncompute", "wake: wakeup function threw");
    }
}

// Create or reuse a volatile finished with rValue and rDetail and cache it as eState. Defer
// listener notification on a reused hard-recalc or shared-session rerun xReuseVol to avoid
// re-entering Calc during interpret.
VolRef finishedResult(BridgeState& s, const std::string& cacheKey, sal_Int16 nSheet,
                      const VolRef& xReuseVol, const cpo::uno::Any& rValue,
                      CacheEntry::State eState, bool bShared = false,
                      const org::collaboraoffice::sheet::VolatileResultDetail& rDetail = {})
{
    VolRef xVol = xReuseVol;
    if (xVol.is())
    {
        DeferredNotify* pSlot = queueDeferredNotifySlot(s, xVol);
        const sal_uInt64 nGen = xVol->finishDeferred(rValue, rDetail);
        if (pSlot)
            pSlot->nGeneration = nGen;
    }
    else
    {
        xVol = new PythonComputeVolatileResult(cacheKey);
        xVol->finish(rValue, rDetail); // no listener yet: cannot re-enter
        pruneCache(s);
    }
    CacheEntry& e = s.aCache[cacheKey];
    e = CacheEntry();
    e.xVolatile = xVol.get();
    e.eState = eState;
    e.nSheet = nSheet;
    e.bShared = bShared;
    e.aErrorAt = Clock::now();
    if (xReuseVol.is())
        wake(s); // kit drain notifies listeners
    return xVol;
}
} // namespace

extern "C" SAL_DLLPUBLIC_EXPORT void pythoncompute_set_wakeup(pythoncompute_wakeup_fn fn)
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    s.pWakeup = fn;
    wake(s);
}

extern "C" SAL_DLLPUBLIC_EXPORT void pythoncompute_set_max_payload_bytes(int64_t nBytes)
{
    SolarMutexGuard aSolar;
    // 0 or less: the default, as in coolwsd.xml.
    state().nMaxPayloadBytes = nBytes > 0 ? nBytes : kDefaultMaxPayloadBytes;
}

extern "C" SAL_DLLPUBLIC_EXPORT int pythoncompute_take_session_reset()
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    const bool bRun = s.bSessionResetPending;
    s.bSessionResetPending = false;
    return bRun ? 1 : 0;
}

extern "C" SAL_DLLPUBLIC_EXPORT void pythoncompute_session_reset()
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    // Mark Ok shared entries to rerun in the same volatile (keeping listeners).
    // Pending shared entries rerun after completion. Transient errors keep their retry window.
    for (auto& rItem : s.aCache)
    {
        CacheEntry& rEntry = rItem.second;
        if (!rEntry.bShared)
            continue;
        if (rEntry.eState == CacheEntry::State::Ok)
        {
            rEntry.eState = CacheEntry::State::Rerun;
            rEntry.bClaimable = false;
        }
        else if (rEntry.eState == CacheEntry::State::Pending)
            rEntry.bRerunWhenDone = true;
    }
}

extern "C" SAL_DLLPUBLIC_EXPORT int pythoncompute_take_requests(pythoncompute_request_fn fn,
                                                                void* userdata)
{
    if (!fn)
        return 0;
    std::list<OutItem> aBatch;
    std::vector<DeferredNotify> aNotify;
    {
        SolarMutexGuard aSolar;
        BridgeState& s = state();
        // Deliver deferred #BUSY! notifications after handing off requests, outside
        // interpretation, before replies can arrive. The posted event handles any remainder.
        aNotify.swap(s.aDeferredNotify);
        // Hand off what fits the budget, oldest first; reserve it now.
        const sal_Int64 nBudget = payloadBudget(s, kHandedOffPayloads);
        while (!s.aOutbox.empty())
        {
            const OutItem& rItem = s.aOutbox.front();
            const sal_Int64 nSize
                = static_cast<sal_Int64>(rItem.code.size() + rItem.initScript.size()
                                         + rItem.data.size())
                  + kRequestOverheadBytes;
            if (s.nHandedOffBytes > 0 && nSize > nBudget - s.nHandedOffBytes)
                break;
            auto it = s.aPending.find(rItem.idKey);
            if (it != s.aPending.end())
            {
                it->second.bHandedOff = true;
                s.nHandedOffBytes += it->second.nBytes;
            }
            aBatch.splice(aBatch.end(), s.aOutbox, s.aOutbox.begin());
        }
    }
    // The callback does socket I/O: it must not run under Solar.
    assert(!Application::GetSolarMutex().IsCurrentThread());

    int nDelivered = 0;
    auto itRest = aBatch.begin();
    for (; itRest != aBatch.end(); ++itRest)
    {
        int nOk = 0;
        try
        {
            const OString aId = itRest->idKey.toUtf8();
            const pythoncompute_request aRequest{
                aId.getStr(),
                aId.getLength(),
                itRest->code.data(),
                static_cast<int32_t>(itRest->code.size()),
                itRest->data.empty() ? nullptr : itRest->data.data(),
                static_cast<int32_t>(itRest->data.size()),
                itRest->bShared ? 1 : 0,
                itRest->initScript.empty() ? nullptr : itRest->initScript.data(),
                static_cast<int32_t>(itRest->initScript.size())
            };
            assert(aRequest.idLen >= 0 && aRequest.codeLen >= 0 && aRequest.dataLen >= 0
                   && aRequest.initScriptLen >= 0);
            nOk = fn(userdata, &aRequest);
        }
        catch (...)
        {
            SAL_WARN("scaddins.pythoncompute", "take_requests: callback exception");
        }
        if (!nOk)
            break;
        ++nDelivered;
    }
    if (itRest == aBatch.end())
    {
        notifyRestarted(aNotify);
        return nDelivered;
    }

    // Not delivered: release their reservation and put them back in order, ahead of
    // anything queued meanwhile. Splicing cannot throw.
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    std::list<OutItem> aRest;
    aRest.splice(aRest.end(), aBatch, itRest, aBatch.end());
    for (auto it = aRest.begin(); it != aRest.end();)
    {
        auto itPending = s.aPending.find(it->idKey);
        if (itPending == s.aPending.end())
        {
            it = aRest.erase(it); // finished meanwhile
            continue;
        }
        s.nHandedOffBytes -= itPending->second.nBytes;
        itPending->second.bHandedOff = false;
        ++it;
    }
    s.aOutbox.splice(s.aOutbox.begin(), aRest);
    notifyRestarted(aNotify);
    return nDelivered;
}

extern "C" SAL_DLLPUBLIC_EXPORT int pythoncompute_complete(const char* jsonUtf8, int32_t len)
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    if (!jsonUtf8 || len <= 0)
        return -1;
    const std::string_view json(jsonUtf8, static_cast<size_t>(len));

    VolRef xVol;
    OUString sId; // populated once the reply is parsed, for cleanup in the catch block
    try
    {
        // Skip conversion and image decoding unless the reply id is still pending.
        const auto isPending = [&s](const OUString& rId) { return s.aPending.contains(rId); };
        const ReplyResult aReply = jsonResultToAny(json, isPending);
        sId = aReply.sId;
        if (sId.isEmpty())
        {
            SAL_INFO("scaddins.pythoncompute", "complete: invalid body bytes=" << len);
            return -1;
        }
        auto it = s.aPending.find(sId);
        if (it == s.aPending.end())
        {
            SAL_INFO("scaddins.pythoncompute", "complete: unknown or late id=[" << sId << ']');
            return 0;
        }
        s.aLastReply = Clock::now();
        xVol = it->second.xVolatile;
        const std::string cacheKey = it->second.cacheKey;

        if (!aReply.sError.isEmpty())
            SAL_INFO("scaddins.pythoncompute",
                     "complete: detail=[" << aReply.sError << "] id=[" << sId << ']');

        // Accept one service-side session reset for a shared request, then ignore further
        // resets until requests go idle (reset in startCompute) to prevent reset loops.
        if (aReply.bSessionReset)
        {
            const auto itCache = s.aCache.find(cacheKey);
            if (!s.bHasSessionReset && itCache != s.aCache.end() && itCache->second.bShared)
            {
                s.bHasSessionReset = true;
                s.bSessionResetPending = true;
                SAL_INFO("scaddins.pythoncompute",
                         "complete: service session reset; the document's =PY() cells will run "
                         "again id=["
                             << sId << ']');
            }
            else
            {
                SAL_INFO("scaddins.pythoncompute",
                         "complete: service session reset ignored: isolated request, or before "
                         "the requests idled id=["
                             << sId << ']');
            }
        }

        // State first, finish last: listeners may re-enter getPy().
        erasePending(s, it);
        markCacheEntry(s, cacheKey,
                       aReply.eKind == ResultKind::TransientError ? CacheEntry::State::Error
                                                                  : CacheEntry::State::Ok);
        finishQuietly(xVol, aReply.aValue, makeDetail(aReply.sError, aReply.sTraceback));
        wake(s); // the result freed hand-off room for waiting requests
        return 1;
    }
    catch (...)
    {
        SAL_WARN("scaddins.pythoncompute", "complete: exception id=[" << sId << ']');
        // Never leave a #BUSY! volatile with no pending entry behind.
        auto it = s.aPending.find(sId);
        if (it != s.aPending.end())
        {
            s.aLastReply = Clock::now();
            xVol = it->second.xVolatile;
            markCacheEntry(s, it->second.cacheKey, CacheEntry::State::Error);
            erasePending(s, it);
        }
        if (xVol.is())
        {
            finishQuietly(xVol, makeFormulaErrorAny(FormulaError::NotAvailable),
                          makeDetail(u"Python compute result handling failed"_ustr));
            wake(s);
            return 1;
        }
        return -1;
    }
}

extern "C" SAL_DLLPUBLIC_EXPORT void pythoncompute_reset_for_tests()
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    std::vector<VolRef> aToFinish;
    for (auto& e : s.aPending)
        aToFinish.push_back(std::move(e.second.xVolatile));
    if (s.pDeferredNotifyEvent)
    {
        Application::RemoveUserEvent(s.pDeferredNotifyEvent);
        s.pDeferredNotifyEvent = nullptr;
    }
    s.aDeferredNotify.clear();
    s.aPending.clear();
    s.aCache.clear();
    s.aOutbox.clear();
    s.pWakeup = nullptr;
    s.nPruneAt = 1;
    s.nRetryAfterMs = kRetryAfterMs;
    s.nMinHeldBytes = kMinHeldBytes;
    s.nMaxPayloadBytes = kDefaultMaxPayloadBytes;
    s.nHeldBytes = 0;
    s.nHandedOffBytes = 0;
    s.bSessionResetPending = false;
    s.bHasSessionReset = false;
    s.aLastReply = Clock::time_point();
    for (const VolRef& xVol : aToFinish)
        finishQuietly(xVol, makeFormulaErrorAny(FormulaError::NotAvailable));
}

extern "C" SAL_DLLPUBLIC_EXPORT void pythoncompute_set_min_held_bytes_for_tests(sal_Int64 nBytes)
{
    SolarMutexGuard aSolar;
    state().nMinHeldBytes = nBytes;
}

extern "C" SAL_DLLPUBLIC_EXPORT void pythoncompute_set_retry_ms_for_tests(sal_Int32 retryMs)
{
    SolarMutexGuard aSolar;
    state().nRetryAfterMs = retryMs < 0 ? 0 : retryMs;
}

extern "C" SAL_DLLPUBLIC_EXPORT int pythoncompute_queued_count_for_tests()
{
    SolarMutexGuard aSolar;
    return static_cast<int>(state().aOutbox.size());
}

namespace co::pythoncompute
{
SessionConfig sessionConfig()
{
    const char* pSession = std::getenv("COOL_PYTHON_COMPUTE_SESSION");
    if (pSession && std::string_view(pSession) == "document")
        return SessionConfig::Document;
    return SessionConfig::Isolated;
}

void invalidateForHardRecalc(const PythonComputeVolatileResult* pVol, sal_Int16 nSheet)
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    auto it = s.aCache.find(pVol->cacheKey());
    if (it == s.aCache.end())
        return;
    // Ignore a superseded volatile whose key now belongs to a newer entry.
    if (it->second.xVolatile.get().get() != pVol)
        return;
    if (nSheet >= 0 && it->second.nSheet != nSheet)
        return;
    if (it->second.eState == CacheEntry::State::Pending)
        it->second.bRerunWhenDone = true;
    else
    {
        it->second.eState = CacheEntry::State::Rerun;
        it->second.bClaimable = false;
    }
}

VolRef startCompute(const css::table::CellAddress& rCell, std::u16string_view sCode,
                    const cpo::uno::Sequence<cpo::uno::Any>& aData, bool bShared,
                    std::u16string_view sInitScript)
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();

    std::string code(OUStringToOString(sCode, RTL_TEXTENCODING_UTF8));
    std::string dataJson = buildDataJson(aData);
    // The AddIn checks the init-script cap once per call, before building or queueing a request.
    // Absent and empty scripts are zero bytes and always fit.
    const OString aInitScriptUtf8 = OUStringToOString(sInitScript, RTL_TEXTENCODING_UTF8);
    const sal_Int32 nInitScriptBytes = aInitScriptUtf8.getLength();
    const bool bInitScriptOverCap = nInitScriptBytes > kMaxInitScriptBytes;

    // "shared", the init script and any unpaired surrogate are part of the key: UTF-8 has no form
    // for an unpaired surrogate, so the conversion above writes a '?' for it or drops it, and the
    // surrogate keeps such a request apart from every text that converts to the same bytes.
    const std::optional<UnpairedSurrogate> oSurrogate
        = findUnpairedSurrogate(sCode, sInitScript, aData);
    const std::string cacheKey
        = makeCacheKey(rCell, code, aInitScriptUtf8, dataJson, bShared, oSurrogate);
    const auto now = Clock::now();
    // Set before load only by a brokering kit with python compute enabled.
    // Without it, return Blocked instead of leaving the cell #BUSY! forever.
    const bool bBrokered = std::getenv("COOL_PYTHON_COMPUTE") != nullptr;

    VolRef xReuseVol;
    auto itCache = s.aCache.find(cacheKey);
    if (itCache != s.aCache.end())
    {
        CacheEntry& rEntry = itCache->second;
        VolRef xVol = rEntry.xVolatile.get();
        if (xVol.is())
        {
            // Reuse the volatile on Rerun to keep Calc's existing listener attached.
            if (rEntry.eState == CacheEntry::State::Rerun)
            {
                xReuseVol = std::move(xVol);
            }
            else
            {
                const bool bRetry
                    = rEntry.eState == CacheEntry::State::Error
                      && now >= rEntry.aErrorAt + std::chrono::milliseconds(s.nRetryAfterMs);
                if (!bRetry)
                {
                    // Only an Ok result of a brokered shared request is claimable (claimResult()).
                    rEntry.bClaimable
                        = bShared && bBrokered && rEntry.eState == CacheEntry::State::Ok;
                    return xVol; // same cell and params -> same object (AddIn.idl)
                }
                s.aCache.erase(itCache); // transient error whose window passed
            }
        }
        else
            s.aCache.erase(itCache); // lapsed weak reference
    }

    if (!bBrokered)
        return finishedResult(s, cacheKey, rCell.Sheet, xReuseVol,
                              makeFormulaErrorAny(FormulaError::Blocked), CacheEntry::State::Ok);

    if (bInitScriptOverCap)
    {
        SAL_INFO("scaddins.pythoncompute", "startCompute: PythonInitScript is "
                                               << nInitScriptBytes << " UTF-8 bytes");
        const OUString sWhy = "PythonInitScript is " + OUString::number(nInitScriptBytes)
                              + " UTF-8 bytes; the limit is "
                              + OUString::number(kMaxInitScriptBytes) + " bytes";
        return finishedResult(s, cacheKey, rCell.Sheet, xReuseVol,
                              makeFormulaErrorAny(FormulaError::NoValue), CacheEntry::State::Error,
                              bShared, makeDetail(sWhy));
    }

    // Size-check the code, init script and data bytes, as coolwsd does. Transient: the kit may
    // raise the cap after a load-time recalc (non-merged builds).
    const sal_Int64 nBytes = static_cast<sal_Int64>(
        code.size() + static_cast<size_t>(nInitScriptBytes) + dataJson.size());
    if (nBytes > s.nMaxPayloadBytes)
    {
        SAL_INFO("scaddins.pythoncompute",
                 "startCompute: request " << nBytes << " bytes over max_payload_bytes");
        const OUString sWhy = "Request of " + OUString::number(nBytes)
                              + " bytes is over max_payload_bytes ("
                              + OUString::number(s.nMaxPayloadBytes) + ")";
        return finishedResult(s, cacheKey, rCell.Sheet, xReuseVol,
                              makeFormulaErrorAny(FormulaError::NoValue), CacheEntry::State::Error,
                              bShared, makeDetail(sWhy));
    }

    const sal_Int64 nHeldBytes = nBytes + kRequestOverheadBytes;
    const sal_Int64 nHeldCap = std::max(s.nMinHeldBytes, payloadBudget(s, kHeldPayloads));
    if (!s.aPending.empty() && nHeldBytes > nHeldCap - s.nHeldBytes)
    {
        SAL_WARN("scaddins.pythoncompute", "startCompute: " << s.nHeldBytes
                                               << " request bytes held; refused");
        const OUString sWhy = "Pending =PY() requests hold " + OUString::number(s.nHeldBytes)
                              + " bytes; this one would pass the limit of "
                              + OUString::number(nHeldCap) + "; retried later";
        return finishedResult(s, cacheKey, rCell.Sheet, xReuseVol,
                              makeFormulaErrorAny(FormulaError::NotAvailable),
                              CacheEntry::State::Error, bShared, makeDetail(sWhy));
    }

    // The service would get data that is not UTF-8, or another text than the document's: the
    // conversion of code and the init script to UTF-8 writes a '?' for the surrogate and can drop
    // the character after it.
    if (oSurrogate)
    {
        const OUString sWhy = formatUnpairedSurrogateReason(*oSurrogate);
        SAL_INFO("scaddins.pythoncompute", "startCompute: " << sWhy);
        // Deterministic: cached as Error like the oversized init script above.
        return finishedResult(s, cacheKey, rCell.Sheet, xReuseVol,
                              makeFormulaErrorAny(FormulaError::NoValue), CacheEntry::State::Error,
                              bShared, makeDetail(sWhy));
    }

    const bool bReusing = xReuseVol.is();
    VolRef xVol
        = bReusing ? std::move(xReuseVol) : VolRef(new PythonComputeVolatileResult(cacheKey));
    const OUString sId = "py-" + OUString::number(++s.nRequestSeq);

    // Clear the session_reset guard after being idle for the full retry window.
    if (s.aPending.empty() && now >= s.aLastReply + std::chrono::milliseconds(s.nRetryAfterMs))
        s.bHasSessionReset = false;

    // Publish cache and pending, then queue last; roll back on any throw.
    if (!bReusing)
        pruneCache(s);
    try
    {
        s.aPending.emplace(sId, PendingEntry{ xVol, cacheKey, nHeldBytes });
        s.nHeldBytes += nHeldBytes;
        s.aOutbox.push_back(OutItem{ sId, std::move(code), std::string(aInitScriptUtf8),
                                     std::move(dataJson), bShared });
        if (bReusing)
        {
            DeferredNotify* pSlot = queueDeferredNotifySlot(s, xVol);
            CacheEntry& e = s.aCache[cacheKey];
            e.eState = CacheEntry::State::Pending;
            e.nSheet = rCell.Sheet;
            e.bRerunWhenDone = false;
            e.bShared = bShared;
            // Reset claim state for the rerun.
            e.bClaimable = false;
            e.bClaimed = false;
            const sal_uInt64 nGen = xVol->reopenForRerun();
            if (pSlot)
                pSlot->nGeneration = nGen;
        }
        else
        {
            CacheEntry& e = s.aCache[cacheKey];
            e = CacheEntry();
            e.xVolatile = xVol.get();
            e.nSheet = rCell.Sheet;
            e.bShared = bShared;
        }
    }
    catch (...)
    {
        if (auto it = s.aPending.find(sId); it != s.aPending.end())
            erasePending(s, it);
        if (!bReusing)
            s.aCache.erase(cacheKey);
        throw;
    }
    SAL_INFO("scaddins.pythoncompute", "startCompute: queued id=[" << sId << ']');
    wake(s);
    return xVol;
}

bool claimResult(const VolRef& xVol)
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    if (!xVol.is())
        return false;
    // Only a finished result returned by the preceding startCompute() call is claimable.
    auto it = s.aCache.find(xVol->cacheKey());
    if (it == s.aCache.end() || it->second.xVolatile.get() != xVol
        || !std::exchange(it->second.bClaimable, false))
        return false;
    // First claim absorbs the arrival recalculation. A second claim marks the entry Rerun
    // for Calc's follow-up call.
    if (!std::exchange(it->second.bClaimed, true))
        return false;
    it->second.eState = CacheEntry::State::Rerun;
    return true;
}
} // namespace co::pythoncompute

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
