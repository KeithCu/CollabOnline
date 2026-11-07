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

#include <config.h>

#include "PythonComputeEmitter.hpp"

#if PYTHON_COMPUTE_ENABLED

#include "Kit.hpp"

#include <common/ConfigUtil.hpp>
#include <common/Log.hpp>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <dlfcn.h>
#include <memory>
#include <string>

namespace
{
// Same layout as pythoncompute_request in bridge.h.
struct ComputeRequest
{
    const char* id;
    std::int32_t idLen;
    const char* code;
    std::int32_t codeLen;
    const char* data; // JSON, or null when no data argument was passed
    std::int32_t dataLen;
};

static_assert(sizeof(ComputeRequest) == 6 * sizeof(const char*),
              "ComputeRequest must match pythoncompute_request in bridge.h");
static_assert(offsetof(ComputeRequest, id) == 0, "ComputeRequest::id must match bridge.h");
static_assert(offsetof(ComputeRequest, idLen) == 1 * sizeof(const char*),
              "ComputeRequest::idLen must match bridge.h");
static_assert(offsetof(ComputeRequest, code) == 2 * sizeof(const char*),
              "ComputeRequest::code must match bridge.h");
static_assert(offsetof(ComputeRequest, codeLen) == 3 * sizeof(const char*),
              "ComputeRequest::codeLen must match bridge.h");
static_assert(offsetof(ComputeRequest, data) == 4 * sizeof(const char*),
              "ComputeRequest::data must match bridge.h");
static_assert(offsetof(ComputeRequest, dataLen) == 5 * sizeof(const char*),
              "ComputeRequest::dataLen must match bridge.h");

using WakeupFn = void (*)();
using RequestFn = int (*)(void* userdata, const ComputeRequest* request);
using SetWakeupFn = void (*)(WakeupFn);
using SetMaxPayloadFn = void (*)(std::int64_t);
using TakeRequestsFn = int (*)(RequestFn, void*);
using CompleteFn = int (*)(const char* jsonUtf8, std::int32_t len);

/// Matches security.python_compute.max_payload_bytes in coolwsd.xml.in.
constexpr std::int64_t DEFAULT_MAX_PAYLOAD_BYTES = 16 * 1024 * 1024;

// Kit poll thread only.
SetWakeupFn gSetWakeup = nullptr;
SetMaxPayloadFn gSetMaxPayload = nullptr;
TakeRequestsFn gTakeRequests = nullptr;
CompleteFn gComplete = nullptr;
bool gInstalled = false;

void assertKitThread()
{
    if (KitSocketPoll* poll = KitSocketPoll::getMainPoll())
        poll->assertCorrectThread();
}

/// Merged builds export the AddIn's symbols globally; otherwise look in the AddIn
/// library once Calc has loaded it (NOLOAD never loads it, so runs no constructors).
void* findSymbol(const char* name)
{
    if (void* p = dlsym(RTLD_DEFAULT, name))
        return p;
    void* lib = dlopen("libpythoncomputelo.so", RTLD_NOW | RTLD_NOLOAD);
    return lib ? dlsym(lib, name) : nullptr; // keep the reference: the AddIn stays loaded
}

/// Cheap when the AddIn is absent (e.g. non-Calc documents): one failed lookup.
bool resolveSymbols()
{
    if (gComplete)
        return true;
    gSetWakeup = reinterpret_cast<SetWakeupFn>(findSymbol("pythoncompute_set_wakeup"));
    if (!gSetWakeup)
        return false;
    gSetMaxPayload
        = reinterpret_cast<SetMaxPayloadFn>(findSymbol("pythoncompute_set_max_payload_bytes"));
    gTakeRequests = reinterpret_cast<TakeRequestsFn>(findSymbol("pythoncompute_take_requests"));
    gComplete = reinterpret_cast<CompleteFn>(findSymbol("pythoncompute_complete"));
    if (gSetMaxPayload && gTakeRequests && gComplete)
        return true;
    gComplete = nullptr; // never half-installed
    return false;
}

void drainMainDocument()
{
    try
    {
        KitSocketPoll* poll = KitSocketPoll::getMainPoll();
        if (!poll)
            return;
        const std::shared_ptr<Document> doc = poll->getDocument();
        if (doc)
            pythoncompute::drain(*doc);
    }
    catch (const std::exception& ex)
    {
        LOG_ERR("pythoncompute: drain failed: " << ex.what());
    }
}

/// Called by the AddIn with SolarMutex held: only queue a callback, never block.
void wakeup()
{
    if (KitSocketPoll* poll = KitSocketPoll::getMainPoll())
        poll->addCallback([] { drainMainDocument(); });
}

// Build the binary frame: "pythoncompute: id=<n> code=<n>[ data=<n>]\n", followed by the id,
// code, and data bytes in that order.
std::string buildFrame(const ComputeRequest& request)
{
    std::string frame = "pythoncompute: id=" + std::to_string(request.idLen)
                        + " code=" + std::to_string(request.codeLen);
    if (request.data)
        frame += " data=" + std::to_string(request.dataLen);
    frame += '\n';
    frame.reserve(frame.size() + static_cast<std::size_t>(request.idLen)
                  + static_cast<std::size_t>(request.codeLen)
                  + (request.data ? static_cast<std::size_t>(request.dataLen) : 0));
    frame.append(request.id, static_cast<std::size_t>(request.idLen));
    frame.append(request.code, static_cast<std::size_t>(request.codeLen));
    if (request.data)
        frame.append(request.data, static_cast<std::size_t>(request.dataLen));
    return frame;
}

/// Called by pythoncompute_take_requests without SolarMutex.
int sendRequest(void* userdata, const ComputeRequest* request)
{
    auto* doc = static_cast<Document*>(userdata);
    if (!doc || !request)
        return 0;
    assert(request->idLen >= 0 && request->codeLen >= 0 && request->dataLen >= 0);
    try
    {
        return doc->sendFrame(buildFrame(*request), WSOpCode::Binary) ? 1 : 0;
    }
    catch (const std::exception& ex)
    {
        LOG_ERR("pythoncompute: send failed: " << ex.what());
        return 0;
    }
}
} // namespace

namespace pythoncompute
{
void ensureWakeup()
{
    assertKitThread();
    if (gInstalled || !resolveSymbols())
        return;
    std::int64_t maxPayload = ConfigUtil::getInt("security.python_compute.max_payload_bytes",
                                                 static_cast<int>(DEFAULT_MAX_PAYLOAD_BYTES));
    // 0 or less means the default, in the AddIn as in coolwsd.
    gSetMaxPayload(maxPayload);
    gSetWakeup(&wakeup); // wakes at once if requests are already queued
    gInstalled = true;
    LOG_INF("pythoncompute: AddIn wakeup installed, max_payload_bytes=" << maxPayload);
}

void drain(Document& doc)
{
    assertKitThread();
    if (doc.isLoadOngoing())
        return; // drained again right after onLoad
    // Skip background save processes: they forward text only and must not duplicate parent ids.
    if (doc.isBackgroundSaveProcess())
        return;
    ensureWakeup();
    // Send document-level frames. On failure, remaining items stay queued for the next drain.
    if (!gTakeRequests)
        return;
    const int sent = gTakeRequests(&sendRequest, &doc);
    LOG_DBG("pythoncompute: drained " << sent << " request(s)");
}

void completeFromJson(const std::string& json)
{
    assertKitThread();
    if (!gComplete)
    {
        LOG_WRN("pythoncompute: result before the AddIn is loaded; dropped, bytes=" << json.size());
        return;
    }
    const int rc = gComplete(json.data(), static_cast<std::int32_t>(json.size()));
    if (rc < 0)
        LOG_WRN("pythoncompute: invalid result body, bytes=" << json.size());
    else if (rc == 0)
        LOG_DBG("pythoncompute: late or unknown result id, ignored");
}
} // namespace pythoncompute

#else // !PYTHON_COMPUTE_ENABLED

namespace pythoncompute
{
void ensureWakeup() {}
void drain(Document&) {}
void completeFromJson(const std::string&) {}
} // namespace pythoncompute

#endif

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
