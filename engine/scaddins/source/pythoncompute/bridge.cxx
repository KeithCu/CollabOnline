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
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace css;
using namespace cpo;
using namespace co::pythoncompute;

// The kit mirrors this struct as ComputeRequest in Online's kit/PythonComputeEmitter.cpp.
static_assert(sizeof(pythoncompute_request) == 6 * sizeof(const char*),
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

namespace
{
using Clock = std::chrono::steady_clock;
using VolRef = rtl::Reference<PythonComputeVolatileResult>;

// Minimum time a transient error stays shown before a recalc may resend the request.
// Avoids a finish -> modified -> recalc -> request storm.
constexpr sal_Int32 kRetryAfterMs = 30000;
// Hand-off budget in units of max_payload_bytes, counting code, data, and overhead per request.
// Excess requests wait as #BUSY! without failing and drain as results arrive. The first
// request always goes.
constexpr sal_Int64 kHandedOffPayloads = 16;
// Kit memory backstop (units of max_payload_bytes, floored at kMinHeldBytes) for all pending
// requests, waiting or handed off. Past it, new requests return a transient error (retried
// after kRetryAfterMs). The sole pending request is never refused.
constexpr sal_Int64 kHeldPayloads = 4 * kHandedOffPayloads;
constexpr sal_Int64 kMinHeldBytes = sal_Int64(1) << 30;
/** Default for security.python_compute.max_payload_bytes; the kit passes the real value. */
constexpr sal_Int64 kDefaultMaxPayloadBytes = 16 * 1024 * 1024;

struct CacheEntry
{
    enum class State
    {
        Pending,
        Ok,
        Error,
        Rerun
    };
    unotools::WeakReference<PythonComputeVolatileResult> xVolatile;
    State eState = State::Pending;
    sal_Int16 nSheet = -1;
    bool bRerunWhenDone = false;
    Clock::time_point aErrorAt; ///< when the transient error came; retry after nRetryAfterMs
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
    sal_Int64 nBytes = 0; ///< code and data bytes plus kRequestOverheadBytes
    bool bHandedOff = false; ///< the kit holds it (counted in nHandedOffBytes)
};

struct OutItem
{
    OUString idKey;
    std::string code; // UTF-8
    std::string data; // JSON, empty when call has no data
};

/** All AddIn state. Guarded by SolarMutex only. Heap allocated and never deleted, so no UNO
 *  reference is destroyed after DeInitVCL at process exit. */
struct BridgeState
{
    std::unordered_map<OUString, PendingEntry> aPending; // key: request id
    std::unordered_map<std::string, CacheEntry> aCache; // key: SHA-256 of cell+code+data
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

// Hash fixed-width rCell coordinates, code, NUL, and dataJson with SHA-256 to keep each entry at
// 64 bytes. The fixed-width prefix cannot run into code bytes. JSON contains no NUL, letting the
// NUL byte split code from data.
std::string makeCacheKey(const css::table::CellAddress& rCell, std::string_view code,
                         std::string_view dataJson)
{
    comphelper::Hash aHash(comphelper::HashType::SHA256);
    const sal_Int32 aCoords[3] = { rCell.Sheet, rCell.Column, rCell.Row };
    aHash.update(aCoords, sizeof(aCoords));
    aHash.update(code.data(), code.size());
    aHash.update("", 1);
    aHash.update(dataJson.data(), dataJson.size());
    return comphelper::hashToString(aHash.finalize());
}

void notifyDeferred(void*, void*)
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();
    s.pDeferredNotifyEvent = nullptr;
    std::vector<DeferredNotify> aNotify;
    aNotify.swap(s.aDeferredNotify);
    for (const DeferredNotify& rItem : aNotify)
    {
        if (!rItem.xVolatile.is())
            continue;
        try
        {
            rItem.xVolatile->notifyIfGeneration(rItem.nGeneration);
        }
        catch (...)
        {
            SAL_WARN("scaddins.pythoncompute", "notifyDeferred: exception");
        }
    }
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

void finishQuietly(const VolRef& xVol, const cpo::uno::Any& rValue)
{
    if (!xVol.is())
        return;
    try
    {
        xVol->finish(rValue);
    }
    catch (...)
    {
        SAL_WARN("scaddins.pythoncompute", "finish: exception");
    }
}

/** Marks the cache entry of a pending request. A pending entry's key is never reused: its
 *  volatile cannot lapse (aPending holds it) and its state is not Error. */
void markCacheEntry(BridgeState& s, const std::string& cacheKey, bool bTransient)
{
    auto it = s.aCache.find(cacheKey);
    if (it == s.aCache.end())
        return;
    if (it->second.bRerunWhenDone)
    {
        it->second.bRerunWhenDone = false;
        it->second.eState = CacheEntry::State::Rerun;
    }
    else if (bTransient)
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

// Create or reuse a volatile finished with rValue and cache it as eState.
// Defer listener notification on reused xReuseVol to avoid re-entering Calc during interpret.
VolRef finishedResult(BridgeState& s, const std::string& cacheKey, sal_Int16 nSheet,
                      const VolRef& xReuseVol, const cpo::uno::Any& rValue,
                      CacheEntry::State eState)
{
    VolRef xVol = xReuseVol;
    if (xVol.is())
    {
        DeferredNotify* pSlot = queueDeferredNotifySlot(s, xVol);
        const sal_uInt64 nGen = xVol->finishDeferred(rValue);
        if (pSlot)
            pSlot->nGeneration = nGen;
    }
    else
    {
        xVol = new PythonComputeVolatileResult(cacheKey);
        xVol->finish(rValue); // no listener yet: cannot re-enter
        pruneCache(s);
    }
    CacheEntry& e = s.aCache[cacheKey];
    e = CacheEntry();
    e.xVolatile = xVol.get();
    e.eState = eState;
    e.nSheet = nSheet;
    e.aErrorAt = Clock::now();
    return xVol;
}

// Ask the kit to drain the outbox. Never coalesce wakeups: a drain during load or background
// save takes nothing and a flag would drop later wakeups. Without a poll, the kit drains after
// load.
void wake(BridgeState& s)
{
    if (!s.pWakeup || s.aOutbox.empty())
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

extern "C" SAL_DLLPUBLIC_EXPORT int pythoncompute_take_requests(pythoncompute_request_fn fn,
                                                                void* userdata)
{
    if (!fn)
        return 0;
    std::list<OutItem> aBatch;
    {
        SolarMutexGuard aSolar;
        BridgeState& s = state();
        // Hand off what fits the budget, oldest first; reserve it now.
        const sal_Int64 nBudget = payloadBudget(s, kHandedOffPayloads);
        while (!s.aOutbox.empty())
        {
            const OutItem& rItem = s.aOutbox.front();
            const sal_Int64 nSize = static_cast<sal_Int64>(rItem.code.size() + rItem.data.size())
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
            };
            assert(aRequest.idLen >= 0 && aRequest.codeLen >= 0 && aRequest.dataLen >= 0);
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
        return nDelivered;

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
    OUString sId; // populated once "id" is read for cleanup in the catch block
    try
    {
        cpo::uno::Any aResult;
        OUString sErr;
        // Skip conversion and image decoding unless the reply id is still pending.
        const auto isPending = [&s](const OUString& rId) { return s.aPending.contains(rId); };
        const ResultKind eKind = jsonResultToAny(json, aResult, sErr, &sId, isPending);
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
        xVol = it->second.xVolatile;
        const std::string cacheKey = it->second.cacheKey;

        if (!sErr.isEmpty())
            SAL_INFO("scaddins.pythoncompute",
                     "complete: detail=[" << sErr << "] id=[" << sId << ']');

        // State first, finish last: listeners may re-enter getPy().
        erasePending(s, it);
        markCacheEntry(s, cacheKey, eKind == ResultKind::TransientError);
        finishQuietly(xVol, aResult);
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
            xVol = it->second.xVolatile;
            markCacheEntry(s, it->second.cacheKey, true);
            erasePending(s, it);
        }
        if (xVol.is())
        {
            finishQuietly(xVol, makeFormulaErrorAny(FormulaError::NotAvailable));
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
        it->second.eState = CacheEntry::State::Rerun;
}

VolRef startCompute(const css::table::CellAddress& rCell, std::u16string_view sCode,
                    const cpo::uno::Sequence<cpo::uno::Any>& aData)
{
    SolarMutexGuard aSolar;
    BridgeState& s = state();

    std::string code(OUStringToOString(sCode, RTL_TEXTENCODING_UTF8));
    std::string dataJson = buildDataJson(aData);
    const std::string cacheKey = makeCacheKey(rCell, code, dataJson);
    const auto now = Clock::now();

    VolRef xReuseVol;
    auto itCache = s.aCache.find(cacheKey);
    if (itCache != s.aCache.end())
    {
        VolRef xVol = itCache->second.xVolatile.get();
        if (xVol.is())
        {
            if (itCache->second.eState == CacheEntry::State::Rerun)
            {
                xReuseVol = std::move(xVol);
            }
            else
            {
                const bool bRetry
                    = itCache->second.eState == CacheEntry::State::Error
                      && now >= itCache->second.aErrorAt
                                    + std::chrono::milliseconds(s.nRetryAfterMs);
                if (!bRetry)
                    return xVol; // same cell and params -> same object (AddIn.idl)
                s.aCache.erase(itCache); // transient error whose window passed
            }
        }
        else
            s.aCache.erase(itCache); // lapsed weak reference
    }

    // Only a kit built to broker =PY() with security.python_compute.enable on sets this
    // (before any load); without it (feature off, desktop, mobile, Online built without python
    // compute) a request would stay #BUSY! forever.
    if (!std::getenv("COOL_PYTHON_COMPUTE"))
        return finishedResult(s, cacheKey, rCell.Sheet, xReuseVol,
                              makeFormulaErrorAny(FormulaError::Blocked), CacheEntry::State::Ok);

    // Size-check the code and data bytes, as coolwsd does. Transient: the kit may raise the cap
    // after a load-time recalc (non-merged builds).
    const sal_Int64 nBytes = static_cast<sal_Int64>(code.size() + dataJson.size());
    if (nBytes > s.nMaxPayloadBytes)
    {
        SAL_INFO("scaddins.pythoncompute",
                 "startCompute: request " << nBytes << " bytes over max_payload_bytes");
        return finishedResult(s, cacheKey, rCell.Sheet, xReuseVol,
                              makeFormulaErrorAny(FormulaError::NoValue), CacheEntry::State::Error);
    }

    const sal_Int64 nHeldBytes = nBytes + kRequestOverheadBytes;
    const sal_Int64 nHeldCap = std::max(s.nMinHeldBytes, payloadBudget(s, kHeldPayloads));
    if (!s.aPending.empty() && nHeldBytes > nHeldCap - s.nHeldBytes)
    {
        SAL_WARN("scaddins.pythoncompute", "startCompute: " << s.nHeldBytes
                                               << " request bytes held; refused");
        return finishedResult(s, cacheKey, rCell.Sheet, xReuseVol,
                              makeFormulaErrorAny(FormulaError::NotAvailable),
                              CacheEntry::State::Error);
    }

    const bool bReusing = xReuseVol.is();
    VolRef xVol
        = bReusing ? std::move(xReuseVol) : VolRef(new PythonComputeVolatileResult(cacheKey));
    const OUString sId = "py-" + OUString::number(++s.nRequestSeq);

    // Publish cache and pending, then queue last; roll back on any throw.
    if (!bReusing)
        pruneCache(s);
    try
    {
        s.aPending.emplace(sId, PendingEntry{ xVol, cacheKey, nHeldBytes });
        s.nHeldBytes += nHeldBytes;
        s.aOutbox.push_back(OutItem{ sId, std::move(code), std::move(dataJson) });
        if (bReusing)
        {
            DeferredNotify* pSlot = queueDeferredNotifySlot(s, xVol);
            CacheEntry& e = s.aCache[cacheKey];
            e.eState = CacheEntry::State::Pending;
            e.nSheet = rCell.Sheet;
            e.bRerunWhenDone = false;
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
} // namespace co::pythoncompute

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
