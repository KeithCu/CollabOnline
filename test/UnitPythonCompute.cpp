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

#include <WopiTestServer.hpp>
#include <common/JsonUtil.hpp>
#include <common/Message.hpp>
#include <common/Unit.hpp>
#include <common/Util.hpp>
#include <lokassert.hpp>
#include <net/HttpRequest.hpp>
#include <test/SavedEnvironmentVariable.hpp>
#include <wsd/COOLWSD.hpp>
#include <wsd/ClientSession.hpp>
#include <wsd/DocumentBroker.hpp>

#include <Poco/Dynamic/Var.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>
#include <Poco/Net/HTTPRequest.h>
#include <Poco/Net/MessageHeader.h>
#include <Poco/Net/NameValueCollection.h>
#include <Poco/StreamCopier.h>
#include <Poco/URI.h>
#include <Poco/Util/Application.h>
#include <Poco/Util/LayeredConfiguration.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(ENABLE_PYTHON_COMPUTE) && ENABLE_PYTHON_COMPUTE

namespace
{
struct MultipartExecuteParts
{
    std::string meta;
    std::string code;
    std::string data;
    std::string metaType; // Content-Type of each part
    std::string codeType;
    std::string dataType;
    std::string order; // part names in body order, comma-separated
    bool hasData = false;
    bool transferEncoding = false; // any part has Content-Transfer-Encoding
    std::string initScript;
    std::string initScriptType;
    bool hasInitScript = false;
};

std::optional<std::string> extractMultipartBoundary(const std::string& contentType)
{
    std::string mediaType;
    Poco::Net::NameValueCollection params;
    Poco::Net::MessageHeader::splitParameters(contentType, mediaType, params);
    if (Util::toLower(mediaType).compare(0, 10, "multipart/") != 0)
        return std::nullopt;
    if (!params.has("boundary"))
        return std::nullopt;
    const std::string boundary = params.get("boundary");
    if (boundary.empty())
        return std::nullopt;
    return boundary;
}

std::optional<std::string> nameFromContentDisposition(const std::string& disposition)
{
    std::string label;
    Poco::Net::NameValueCollection params;
    Poco::Net::MessageHeader::splitParameters(disposition, label, params);
    if (label != "form-data" || !params.has("name"))
        return std::nullopt;
    const std::string n = params.get("name");
    if (n.empty())
        return std::nullopt;
    return n;
}

// Parse an execute body with the production http::MultipartDataParser.
std::optional<MultipartExecuteParts> parseMultipartExecute(const std::string& contentType,
                                                           std::string_view body)
{
    MultipartExecuteParts out;

    auto boundaryOpt = extractMultipartBoundary(contentType);
    if (!boundaryOpt)
        return std::nullopt;

    // readPart skips any preamble, whereas CoolWSD sends none.
    if (!body.starts_with("--" + *boundaryOpt + "\r\n"))
        return std::nullopt;

    http::MultipartDataParser parser(*boundaryOpt);
    std::string_view remaining(body);
    bool seenMeta = false;
    bool seenCode = false;

    // readPart consumes through the byte before the next boundary.
    while (!parser.isLast())
    {
        http::Header partHeader;
        std::string_view partBody;
        const int64_t consumed = parser.readPart(remaining, partHeader, partBody);
        if (consumed <= 0)
            return std::nullopt;

        const std::string disp = partHeader.get("Content-Disposition");
        if (disp.empty())
            return std::nullopt;
        const auto nameOpt = nameFromContentDisposition(disp);
        if (!nameOpt || nameOpt->empty())
            return std::nullopt;
        const std::string& name = *nameOpt;
        std::string payload(partBody.data(), partBody.size());
        std::string partType = partHeader.getContentType();
        out.transferEncoding = out.transferEncoding || partHeader.has("Content-Transfer-Encoding");
        if (!out.order.empty())
            out.order += ',';
        out.order += name;

        if (name == "meta")
        {
            if (seenMeta)
                return std::nullopt;
            seenMeta = true;
            out.meta = std::move(payload);
            out.metaType = std::move(partType);
        }
        else if (name == "code")
        {
            if (seenCode)
                return std::nullopt;
            seenCode = true;
            out.code = std::move(payload);
            out.codeType = std::move(partType);
        }
        else if (name == "data")
        {
            if (out.hasData)
                return std::nullopt;
            out.hasData = true;
            out.data = std::move(payload);
            out.dataType = std::move(partType);
        }
        else if (name == "init_script")
        {
            if (out.hasInitScript)
                return std::nullopt;
            out.hasInitScript = true;
            out.initScript = std::move(payload);
            out.initScriptType = std::move(partType);
        }
        else
            return std::nullopt;

        remaining = remaining.substr(static_cast<std::size_t>(consumed));
    }

    // The close delimiter must end the body after the last part.
    if (remaining != "\r\n--" + *boundaryOpt + "--\r\n" || !seenMeta || !seenCode)
        return std::nullopt;

    return out;
}
} // namespace

/// End to end: =PY() cells -> AddIn -> kit -> wsd -> mock service -> cell values, read back
/// with gettextselection. One instance per scenario.
class UnitPythonCompute final : public WopiTestServer
{
public:
    enum class Scenario
    {
        Load, ///< a saved =PY() cell is computed on load
        Disabled, ///< off in coolwsd.xml, kit forked with it on: wsd refuses, no POST, #VALUE!
        TooLarge, ///< code and data at max_payload_bytes POST, one byte more is #VALUE!
        CloseMidFlight, ///< the doc closes while POSTs are open: the broker goes promptly
        QueueFifo, ///< past 8 in flight requests wait, unrefused, and are sent in order
        ResponseTooLarge, ///< replies over max_payload_bytes, with and without Content-Length
        ViewClosed, ///< the view that sent the request closes; the result still lands
        ServiceErrors, ///< timeout, slow reply inside slack, 500, 503, and non-JSON
        Refused, ///< nothing listens at the service URL
        Multipart, ///< multipart/form-data part order, Content-Types, and data part
        KitFrame, ///< malformed frames dropped, codeless or oversized ones refused,
                  ///< in-flight duplicate dropped
        QueuedDuplicate, ///< repeated id waiting in the queue is dropped
        Images, ///< valid, invalid, and oversized image replies
        InitScript, ///< a document's PythonInitScript goes in an init_script part

        // Shared session
        DocumentShared, ///< document mode + property: one session_id, serial POSTs, close reset
        SharedRerun, ///< shared: exact POSTs on finish, hard recalc, and edits
        SharedOrder, ///< shared: FIFO order of A1:A3 on load and hard recalc
        DocumentIsolated, ///< document mode without property: no session
        IsolatedWithProperty, ///< isolated mode with property: no session
        SharedWord, ///< unknown "shared" mode: falls back to isolated
        IsolatedBesideShared, ///< isolated request does not wait behind a blocked shared one

        // Shared session: reset
        SharedReset, ///< Reset Python Session: one reset, then every cell reruns in same session
        ResetBehindQueued, ///< reset queued behind a waiting first shared request runs after it
        SharedServiceReset, ///< service session_reset reply reruns every cell once

        // Error cases: session start and reset
        StartFails, ///< throwing starts create no session and keep draining the queue
        SharedResetFails, ///< 503 on reset: no rerun POSTs, view notified
        SharedResetUnsupported, ///< URL not ending in /execute: no reset, view notified
        SharedResetForbidden, ///< reset host outside KIT allowlist: no reset, kind=unsupported
        ResetReadOnly, ///< reset from read-only view: refused and view notified
    };

private:
    enum class Phase
    {
        Load,
        WaitLoad,
        Check, ///< reading the cells back
        CloseView, ///< CloseMidFlight and ViewClosed: close a view from invokeWSDTest
        WaitDestroy,
        WaitViewGone, ///< ViewClosed: the held result is released once wsd dropped view 0
        WaitReset, ///< shared session: document closed, waiting for session reset
        Done
    };

    /// Script timeout in meta. The HTTP session waits this plus slack.
    static constexpr int kTimeoutSecs = 10;
    /// CloseMidFlight passes when the broker is destroyed well inside kTimeoutSecs.
    static constexpr std::chrono::seconds kPromptTeardown{ 5 };
    /// TooLarge cap: matches A1 code plus data, above a reply and below a multipart body.
    /// Kits keep the first scenario's cap, letting wsd refuse A2 in a full run (AddIn standalone).
    static constexpr int kSmallPayloadCap = 32;
    /// ResponseTooLarge cap: well above its requests, while padded replies exceed it.
    static constexpr int kSmallReplyCap = 4096;
    static constexpr int kDefaultPayloadCap = 16 * 1024 * 1024; ///< matches coolwsd.xml
    static constexpr std::size_t kInFlight = 8; ///< wsd's MAX_PYTHON_COMPUTE_IN_FLIGHT
    static constexpr std::size_t kQueueTotal = kInFlight + 4; ///< QueueFifo: 4 wait
    static constexpr std::size_t kMaxIdBytes = 256; ///< wsd's MAX_PYTHON_COMPUTE_ID_BYTES
    /// ServiceErrors: delay before answering the slow POST. Past the script timeout
    /// but inside wsd's slack, letting the service's answer reach the kit.
    static constexpr std::chrono::seconds kSlowAnswer{ 2 };
    /// Max wait for IsolatedBesideShared's isolated request to reach the service.
    static constexpr std::chrono::seconds kBesideWait{ 2 };
    /// Unterminated IPv6 host that makes Poco::URI throw and provides no reset endpoint.
    static constexpr std::string_view kMalformedUrl = "http://[::1/v1/execute";
    /// SharedServiceReset POST milestones: initial A1:A3 (3), edited A2/A3 error replies
    /// where only the first sets session_reset (+2), and rerun A1:A3 (+3).
    static constexpr std::size_t kServiceResetFirst = 3;
    static constexpr std::size_t kServiceResetEdited = kServiceResetFirst + 2;
    static constexpr std::size_t kServiceResetTotal = kServiceResetEdited + 3;

    const Scenario _scenario;
    std::atomic<Phase> _phase{ Phase::Load };
    std::chrono::steady_clock::time_point _closedAt;

    // Cells to read back, in order, and the view that reads them.
    std::vector<std::pair<std::string, std::string>> _expect; ///< cell -> text
    std::size_t _checked = 0;
    std::atomic<bool> _querying{ false };
    std::atomic<bool> _viewGone{ false };
    int _readView = 0;
    std::mutex _sessionMutex;
    std::weak_ptr<ClientSession> _session; ///< first view's session

    // The service side. Sockets are only touched on websrv_poll, where requests arrive.
    std::vector<std::pair<std::shared_ptr<StreamSocket>, std::string>> _held; ///< with code
    bool _releaseAll = false; ///< answer new POSTs at once
    std::size_t _toRelease = 0; ///< POSTs still to answer, held or not yet arrived
    std::atomic<std::size_t> _postCount{ 0 };
    std::atomic<std::size_t> _answered{ 0 };
    int _lastQueued = 0; ///< QueueFifo: the last waiting request POSTed
    /// ServiceErrors: slow POST is held. Set on the web poll and answered from the main thread.
    std::atomic<bool> _slowHeld{ false };
    std::optional<std::chrono::steady_clock::time_point> _slowSeen; ///< main thread only
    bool _queuedReleased = false; ///< QueuedDuplicate, main thread: queued POST answered
    /// ServiceErrors, Images: transient error texts received by the kit. Static because the kit
    /// socket keeps the connecting instance and another instance may receive the frame.
    /// Also guards InjectedErrors and InjectedReplies.
    static inline std::mutex TransientErrorsMutex;
    static inline std::set<std::string> TransientErrors;
    static inline std::map<std::string, std::string> InjectedErrors; ///< id -> error
    // Multipart: B1:B4 cell inputs (fraction, exponent, quoted/escaped non-ASCII text, empty).
    static inline const std::vector<std::string> kGridCells{ "0.1", "1.5e+30", "a\"b\\c\xC3\xA9",
                                                             "=\"\"" };
    static constexpr std::string_view k503Text = "Service \"down\": \\ caf\xC3\xA9\n";

    // Expected POST parts and mock result for Multipart and KitFrame.
    // Empty data means no data part unless hasGridData is set. Empty id means a py- id.
    struct PostCase
    {
        std::string_view code;
        std::string_view data; // exact expected bytes, or empty if none
        int result;
        std::string id;
        bool hasGridData = false; // data holds B1:B4 as a column, compared as parsed JSON values
    };
    static inline const PostCase kMultipartCases[]{
        // Code containing wsd's boundary prefix should still parse: the random suffix keeps the
        // boundary unique.
        { "result=1#------CoolFormBoundary", "", 1, "" },
        // B1:B4 grid data, compared as parsed JSON values.
        { "result=data", "", 5, "", true },
        // A bare value and the same range should arrive as one bare item and one nested grid.
        { "result=mixed", "", 10, "", true },
        // Quotes, backslashes, non-ASCII, and newlines should arrive unescaped.
        { "result=2 # q\"b\\c\xC3\xA9\n#", "", 2, "" },
    };
    static inline const std::string kInjectedId = "x\"\\\x01y";
    // KitFrame frames expected to POST: an id with a quote, backslash, and control byte,
    // and data null.
    static inline const PostCase kKitFrameCases[]{
        { "result=injected", "", 6, kInjectedId },
        { "result=nulldata", "null", 8, "x-nulldata" },
    };
    // KitFrame: the only injected ids that should get a transient error. Malformed frames
    // are dropped silently. A max-length id is accepted and fails for missing code.
    static inline const std::string kRefused[]{
        "x-nocode",
        "x-emptycode",
        std::string(kMaxIdBytes, 'i'),
        "x-toolarge",
    };
    // QueuedDuplicate: id queued behind 8 in-flight requests and sent twice.
    static inline const std::string kQueuedId = "x-queued";
    struct InjectedReplyCount
    {
        std::size_t ok = 0;
        std::size_t error = 0;
    };
    // KitFrame and QueuedDuplicate: kit replies per injected id, counted by status.
    static inline std::map<std::string, InjectedReplyCount> InjectedReplies;

    // Get reply counts received by the kit for injected request id.
    static InjectedReplyCount injectedReplies(const std::string& id)
    {
        std::lock_guard<std::mutex> lock(TransientErrorsMutex);
        const auto it = InjectedReplies.find(id);
        return it == InjectedReplies.end() ? InjectedReplyCount() : it->second;
    }

    // List ids in kRefused still missing an error reply, space-prefixed, or empty if none.
    static std::string missingRefusals()
    {
        std::lock_guard<std::mutex> lock(TransientErrorsMutex);
        std::string missing;
        for (const std::string& id : kRefused)
            if (InjectedErrors.count(id) == 0)
                missing.append(1, ' ').append(id);
        return missing;
    }

    // Build a kit frame with raw id and optional code and data parts, and shared=1 if shared.
    static std::string kitFrame(const std::string& id, const std::optional<std::string>& code,
                                const std::optional<std::string>& data = std::nullopt,
                                bool shared = false)
    {
        std::string frame = "pythoncompute: id=" + std::to_string(id.size());
        if (code)
            frame += " code=" + std::to_string(code->size());
        if (data)
            frame += " data=" + std::to_string(data->size());
        if (shared)
            frame += " shared=1";
        return frame + '\n' + id + code.value_or("") + data.value_or("");
    }

    // Find the expected POST case for code in the active scenario, or return nullptr.
    const PostCase* findPostCase(std::string_view code) const
    {
        const auto find = [code](const auto& cases) -> const PostCase*
        {
            for (const PostCase& c : cases)
                if (c.code == code)
                    return &c;
            return nullptr;
        };
        return _scenario == Scenario::KitFrame ? find(kKitFrameCases) : find(kMultipartCases);
    }

    // Shared session scenarios. POSTs are recorded on websrv_poll and read on the main thread.
    std::mutex _postsMutex;
    std::vector<std::pair<std::string, std::string>> _posts; // (code, session_id or "")
    std::vector<std::string> _resets; // session_id of each /v1/session/reset POST
    std::string _docKey; // guarded by _postsMutex
    std::atomic<bool> _brokerGone{ false };
    // Hold the first POST until requestsBeforeRelease() kit frames arrive and queue in wsd.
    std::atomic<bool> _firstHeld{ false };
    std::atomic<std::size_t> _kitRequests{ 0 }; // pythoncompute: frames sent by kit
    std::atomic<bool> _kitAskedShared{ false }; // true if any kit frame had shared=1
    // True once views received pythonsessionactive:.
    std::atomic<bool> _pythonSessionActiveSeen{ false };
    // Current stage of a shared scenario (main thread). Each stage edits or recalculates, reads
    // cells back, and verifies POSTs in checkStage().
    std::size_t _stage = 0;
    std::size_t _stagePostsFrom = 0; // index in _posts where current stage begins
    std::vector<std::size_t> _resetsAfter; // POST count recorded before each reset
    std::atomic<bool> _resetFailedSeen{ false }; // view received reset kind=failed
    std::atomic<bool> _resetUnsupportedSeen{ false }; // view received reset kind=unsupported
    std::atomic<bool> _resetNoSessionSeen{ false }; // view received reset kind=nosession
    std::atomic<bool> _resetBusySeen{ false }; // view received reset kind=busy
    std::atomic<bool> _resetReadOnlySeen{ false }; // view received reset kind=readonly
    bool _isolatedResetSent = false; // isolated scenario sent reset (main thread)
    // SharedReset: first reset socket held on websrv_poll until view receives kind=busy.
    std::shared_ptr<StreamSocket> _heldReset;
    bool _releaseReset = false; // websrv_poll: answer held or next reset immediately
    // StartFails probe: send reset while A2 is held, then read a cell to confirm wsd
    // queued the reset behind A3 before malforming the URL and releasing A2.
    enum class ResetProbe
    {
        None,
        Sent, // reset sent
        Read, // follow-up cell read sent
        Queued, // follow-up cell read returned
        Released // URL malformed and A2 released
    };
    std::atomic<ResetProbe> _resetProbe{ ResetProbe::None };
    // IsolatedBesideShared: document broker from the first view, guarded by _postsMutex.
    std::weak_ptr<DocumentBroker> _broker;
    std::optional<std::chrono::steady_clock::time_point> _besideSentAt; // main thread
    std::atomic<bool> _besideAnswered{ false };
    std::atomic<std::size_t> _checkFileInfoCount{ 0 }; // ResetReadOnly: second view is read-only
    bool _readOnlyResetSent = false; // ResetReadOnly (onViewLoaded thread)
    // SharedResetForbidden: saved KIT allowlist restored after the reset check.
    std::optional<SavedEnvironmentVariable> _savedAllowlist;
    // ResetBehindQueued: true once 8 isolated requests and 1 shared request are queued.
    std::atomic<bool> _behindQueued{ false };

    static const char* name(Scenario e)
    {
        switch (e)
        {
            case Scenario::Load: return "UnitPythonComputeLoad";
            case Scenario::Disabled: return "UnitPythonComputeDisabled";
            case Scenario::TooLarge: return "UnitPythonComputeTooLarge";
            case Scenario::CloseMidFlight: return "UnitPythonComputeCloseMidFlight";
            case Scenario::QueueFifo: return "UnitPythonComputeQueueFifo";
            case Scenario::ResponseTooLarge: return "UnitPythonComputeResponseTooLarge";
            case Scenario::ViewClosed: return "UnitPythonComputeViewClosed";
            case Scenario::ServiceErrors: return "UnitPythonComputeServiceErrors";
            case Scenario::Refused: return "UnitPythonComputeRefused";
            case Scenario::Multipart: return "UnitPythonComputeMultipart";
            case Scenario::KitFrame: return "UnitPythonComputeKitFrame";
            case Scenario::QueuedDuplicate: return "UnitPythonComputeQueuedDuplicate";
            case Scenario::Images: return "UnitPythonComputeImages";
            case Scenario::SharedRerun: return "UnitPythonComputeSharedRerun";
            case Scenario::SharedOrder: return "UnitPythonComputeSharedOrder";
            case Scenario::DocumentShared: return "UnitPythonComputeDocumentShared";
            case Scenario::DocumentIsolated: return "UnitPythonComputeDocumentIsolated";
            case Scenario::IsolatedWithProperty: return "UnitPythonComputeIsolatedWithProperty";
            case Scenario::SharedReset: return "UnitPythonComputeSharedReset";
            case Scenario::SharedResetFails: return "UnitPythonComputeSharedResetFails";
            case Scenario::SharedResetUnsupported:
                return "UnitPythonComputeSharedResetUnsupported";
            case Scenario::SharedWord: return "UnitPythonComputeSharedWord";
            case Scenario::StartFails: return "UnitPythonComputeStartFails";
            case Scenario::IsolatedBesideShared: return "UnitPythonComputeIsolatedBesideShared";
            case Scenario::ResetReadOnly: return "UnitPythonComputeResetReadOnly";
            case Scenario::SharedResetForbidden: return "UnitPythonComputeSharedResetForbidden";
            case Scenario::ResetBehindQueued: return "UnitPythonComputeResetBehindQueued";
            case Scenario::SharedServiceReset: return "UnitPythonComputeSharedServiceReset";
            case Scenario::InitScript: return "UnitPythonComputeInitScript";
        }
        return "UnitPythonCompute";
    }

    bool enabled() const { return _scenario != Scenario::Disabled; }

    // Get the script timeout sent in meta. ServiceErrors uses 1 s to time out quickly.
    int timeoutSecs() const { return _scenario == Scenario::ServiceErrors ? 1 : kTimeoutSecs; }

    // Test whether this scenario runs in the document's shared session.
    bool sharedSession() const
    {
        return _scenario == Scenario::SharedRerun || _scenario == Scenario::SharedOrder
               || _scenario == Scenario::DocumentShared
               || _scenario == Scenario::SharedReset || _scenario == Scenario::SharedResetFails
               || _scenario == Scenario::SharedResetUnsupported || _scenario == Scenario::StartFails
               || _scenario == Scenario::IsolatedBesideShared
               || _scenario == Scenario::ResetReadOnly
               || _scenario == Scenario::SharedResetForbidden
               || _scenario == Scenario::ResetBehindQueued
               || _scenario == Scenario::SharedServiceReset;
    }

    // Test whether this scenario also injects isolated requests beside its shared session.
    bool mixesIsolated() const
    {
        return _scenario == Scenario::IsolatedBesideShared
               || _scenario == Scenario::ResetBehindQueued;
    }

    // Count expected reset POSTs (explicit reset plus close reset, or 0 without a reset endpoint).
    std::size_t expectedResets() const
    {
        if (_scenario == Scenario::SharedResetUnsupported)
            return 0;
        if (_scenario == Scenario::SharedReset || _scenario == Scenario::SharedResetFails
            || _scenario == Scenario::ResetBehindQueued)
            return 2;
        return sharedSession() ? 1 : 0;
    }

    // Count kit requests to wait for before releasing the held POST.
    std::size_t requestsBeforeRelease() const
    {
        if (_scenario == Scenario::SharedServiceReset)
            return kServiceResetEdited;
        return _scenario == Scenario::StartFails ? 3 : 2;
    }

    // Get security.python_compute.session for this scenario in wsd.
    std::string sessionConfig() const
    {
        switch (_scenario)
        {
            case Scenario::SharedRerun:
            case Scenario::SharedOrder:
            case Scenario::SharedReset:
            case Scenario::SharedResetFails:
            case Scenario::SharedResetUnsupported:
            case Scenario::StartFails:
            case Scenario::IsolatedBesideShared:
            case Scenario::ResetReadOnly:
            case Scenario::SharedResetForbidden:
            case Scenario::ResetBehindQueued:
            case Scenario::SharedServiceReset:
            case Scenario::DocumentShared:
            case Scenario::DocumentIsolated: return "document";
            case Scenario::SharedWord: return "shared"; // unknown mode falls back to isolated
            default: return "isolated";
        }
    }

    // Test whether this scenario closes the document to verify teardown session reset.
    bool closesDocument() const
    {
        return sharedSession() || _scenario == Scenario::DocumentIsolated
               || _scenario == Scenario::IsolatedWithProperty
               || _scenario == Scenario::SharedWord;
    }

    static std::string queryParameter(const Poco::URI& uri, const std::string& key)
    {
        for (const auto& [param, value] : uri.getQueryParameters())
        {
            if (param == key)
                return value;
        }
        return std::string();
    }

    // Close the document views and wait for teardown and any session reset.
    void closeAndWaitReset()
    {
        _phase = Phase::WaitReset;
        if (_scenario == Scenario::ResetReadOnly)
            deleteSocketAt(1);
        deleteSocketAt(0);
    }

    // Set security.python_compute.url in wsd config.
    static void setServiceUrl(const std::string& url)
    {
        Poco::Util::Application::instance().config().setString("security.python_compute.url", url);
    }

    // Build a JSON service reply body.
    static std::string replyBody(std::string_view status,
                                 std::optional<Poco::Dynamic::Var> result = std::nullopt,
                                 std::optional<std::string_view> error = std::nullopt,
                                 bool sessionReset = false)
    {
        Poco::JSON::Object::Ptr body = new Poco::JSON::Object();
        body->set("status", std::string(status));
        if (result)
            body->set("result", *result);
        if (error)
            body->set("error", std::string(*error));
        if (sessionReset)
            body->set("session_reset", true);
        return JsonUtil::jsonToString(body);
    }

    static void answerResetOk(const std::shared_ptr<StreamSocket>& socket)
    {
        http::Response response(http::StatusCode::OK);
        response.setBody(replyBody("ok"), "application/json");
        socket->sendAndShutdown(response);
    }

    // SharedReset: answer the held session reset on websrv_poll, or the next one on arrival.
    void releaseHeldReset()
    {
        COOLWSD::getWebServerPoll()->addCallback(
            [this]()
            {
                _releaseReset = true;
                if (_heldReset)
                    answerResetOk(std::exchange(_heldReset, nullptr));
            });
    }

    // IsolatedBesideShared: inject an isolated kit frame on the broker thread.
    // The AddIn ignores the reply because the id is unknown.
    void sendIsolatedBeside()
    {
        std::shared_ptr<DocumentBroker> broker;
        {
            std::lock_guard<std::mutex> lock(_postsMutex);
            broker = _broker.lock();
        }
        LOK_ASSERT(broker);
        _besideSentAt = std::chrono::steady_clock::now();
        const std::weak_ptr<DocumentBroker> weakBroker = broker;
        broker->addCallback(
            [weakBroker]()
            {
                if (const std::shared_ptr<DocumentBroker> docBroker = weakBroker.lock())
                    docBroker->handlePythonComputeRequest(std::make_shared<Message>(
                        kitFrame("py-beside", "result=9"), Message::Dir::In));
            });
    }

    // ResetBehindQueued: inject 8 held isolated requests and 1 queued shared request on the
    // broker thread before any session exists.
    void sendBehindQueued()
    {
        std::shared_ptr<DocumentBroker> broker;
        {
            std::lock_guard<std::mutex> lock(_postsMutex);
            broker = _broker.lock();
        }
        LOK_ASSERT(broker);
        const std::weak_ptr<DocumentBroker> weakBroker = broker;
        broker->addCallback(
            [this, weakBroker]()
            {
                const std::shared_ptr<DocumentBroker> docBroker = weakBroker.lock();
                if (!docBroker)
                    return;
                for (std::size_t i = 1; i <= kInFlight; ++i)
                    docBroker->handlePythonComputeRequest(std::make_shared<Message>(
                        kitFrame("py-held-" + std::to_string(i), "result=9"),
                        Message::Dir::In));
                docBroker->handlePythonComputeRequest(std::make_shared<Message>(
                    kitFrame("py-queued", "result=1", std::nullopt, true),
                    Message::Dir::In));
                _behindQueued = true;
            });
    }

    static std::string cellName(std::size_t row) { return "A" + std::to_string(row); }

    // Build a single-string UNO command argument JSON object.
    static std::string stringArgument(const std::string& name, const std::string& value)
    {
        Poco::JSON::Object::Ptr argument = new Poco::JSON::Object();
        argument->set("type", "string");
        argument->set("value", value);
        Poco::JSON::Object::Ptr arguments = new Poco::JSON::Object();
        arguments->set(name, argument);
        return JsonUtil::jsonToString(arguments);
    }

    void goToCell(int view, const std::string& cell)
    {
        sendCommand(view, "uno .uno:GoToCell " + stringArgument("ToPoint", cell));
    }

    // Type text into cell.
    void typeCell(int view, const std::string& cell, const std::string& text)
    {
        goToCell(view, cell);
        sendCommand(view, "uno .uno:EnterString " + stringArgument("StringName", text));
    }

    /// Types =PY("code") into \p cell, which then reads back as \p expected.
    void enterPy(int view, const std::string& cell, const std::string& code,
                 const std::string& expected)
    {
        typeCell(view, cell, "=PY(\"" + code + "\")");
        _expect.emplace_back(cell, expected);
    }

    // Type =PY("code"; ref) into cell and expect it to read back as expected.
    void enterPyRef(int view, const std::string& cell, const std::string& code,
                    const std::string& ref, const std::string& expected)
    {
        goToCell(view, cell);
        sendCommand(view, "uno .uno:EnterString "
                          "{\"StringName\":{\"type\":\"string\",\"value\":\"=PY(\\\""
                              + code + "\\\";" + ref + ")\"}}");
        _expect.emplace_back(cell, expected);
    }

    void expectCell(const std::string& cell, const std::string& expected)
    {
        _expect.emplace_back(cell, expected);
    }

    // Trigger Hard Recalculate on view.
    void hardRecalc(int view) { sendCommand(view, "uno .uno:CalculateHard"); }

    /// Calc interprets a typed cell lazily (on paint or read), and the test paints nothing:
    /// F9 interprets all of them now. Unchanged cells hit the AddIn's cache, so no new requests.
    void recalc(int view) { sendCommand(view, "uno .uno:Calculate"); }

    // Type =PY("code"; args) into cell with formula text args.
    void enterPyWithArgs(int view, const std::string& cell, const std::string& code,
                         const std::string& args, const std::string& expected)
    {
        typeCell(view, cell, "=PY(\"" + code + "\";" + args + ")");
        _expect.emplace_back(cell, expected);
    }

    // Deliver frames to the broker in order inside one broker callback.
    void injectFrames(std::vector<std::string> frames)
    {
        std::shared_ptr<ClientSession> session;
        {
            std::lock_guard<std::mutex> lock(_sessionMutex);
            session = _session.lock();
        }
        LOK_ASSERT_MESSAGE("no session to reach the broker through", session);
        const std::shared_ptr<DocumentBroker> docBroker = session->getDocumentBroker();
        LOK_ASSERT_MESSAGE("the session has no document broker", docBroker);
        {
            // Clear injected replies recorded by earlier scenarios.
            std::lock_guard<std::mutex> lock(TransientErrorsMutex);
            InjectedErrors.clear();
            InjectedReplies.clear();
        }
        docBroker->addCallback(
            [weakBroker = std::weak_ptr<DocumentBroker>(docBroker), frames = std::move(frames)]()
            {
                const std::shared_ptr<DocumentBroker> broker = weakBroker.lock();
                if (!broker)
                    return;
                for (const std::string& frame : frames)
                    broker->handlePythonComputeRequest(
                        std::make_shared<Message>(frame, Message::Dir::Out));
            });
    }

    // Inject malformed, refused, valid, and duplicate frames for KitFrame.
    void injectKitRequests()
    {
        const std::string id = "x-malformed";
        const std::string code = "result=malformed";
        const std::string sizes = "pythoncompute: id=" + std::to_string(id.size())
                                  + " code=" + std::to_string(code.size());
        const std::string parts = '\n' + id + code;
        // Build a meta part, which only wsd should construct.
        Poco::JSON::Object::Ptr metaObj = new Poco::JSON::Object();
        metaObj->set("id", "x-meta");
        metaObj->set("timeout_ms", 1000);
        const std::string meta = JsonUtil::jsonToString(metaObj);
        injectFrames({
            // Malformed frames should be dropped: bad or mismatched lengths, unknown or repeated
            // parts, missing newline, a shared that is not 1 or repeated, missing/empty/
            // oversized/non-UTF-8 id, and a client meta part.
            sizes + " data=1" + parts, sizes + parts + "x",
            "pythoncompute: id=" + std::to_string(id.size()) + " code=x" + parts,
            sizes + "x" + parts,
            "pythoncompute: id=" + std::to_string(id.size())
                + " code=+" + std::to_string(code.size()) + parts,
            sizes + " other=1" + parts + "x", sizes + " code=1" + parts + "x",
            sizes + " id=1" + parts + "x", sizes,
            sizes + " shared=0" + parts, sizes + " shared=1 shared=1" + parts,
            "pythoncompute: code=" + std::to_string(code.size()) + '\n' + code,
            kitFrame("", code), kitFrame(std::string(kMaxIdBytes + 1, 'i'), code),
            kitFrame("x-\xFF", code),
            "pythoncompute: id=" + std::to_string(id.size()) + " meta="
                + std::to_string(meta.size()) + " code=" + std::to_string(code.size()) + '\n' + id
                + meta + code,
            // Refused with transient errors: missing or empty code (including at max id length)
            // and payload one byte over the cap.
            kitFrame("x-nocode", std::nullopt), kitFrame("x-emptycode", ""),
            kitFrame(std::string(kMaxIdBytes, 'i'), std::nullopt),
            kitFrame("x-toolarge", std::string(kDefaultPayloadCap, 'x'), "1"),
            // Valid frames should POST byte for byte.
            kitFrame(kInjectedId, "result=injected"),
            // A duplicate id already in flight should be dropped silently.
            kitFrame(kInjectedId, "result=duplicate"),
            kitFrame("x-nulldata", "result=nulldata", "null") });
    }

    // Fill 8 slots, queue a 9th request, and send its id a second time.
    void injectQueuedDuplicate()
    {
        std::vector<std::string> frames;
        for (std::size_t i = 1; i <= kInFlight; ++i)
            frames.push_back(
                kitFrame("x-slot-" + std::to_string(i), "result=" + std::to_string(i)));
        // One callback handles all frames while the 8 slots stay full, queuing the 9th
        // before its duplicate arrives.
        frames.push_back(kitFrame(kQueuedId, "result=9"));
        frames.push_back(kitFrame(kQueuedId, "result=10"));
        injectFrames(std::move(frames));
    }

    void finish(const std::string& reason)
    {
        _phase = Phase::Done;
        passTest(reason);
    }

    // Report pending KitFrame expectations on timeout, falling back to the default timeout.
    void timeout() override
    {
        if (_scenario == Scenario::KitFrame && _phase == Phase::Check
            && _checked == _expect.size())
        {
            const std::string missing = missingRefusals();
            std::string okReplies;
            for (const PostCase& postCase : kKitFrameCases)
                okReplies.append(1, ' ')
                    .append(postCase.id)
                    .append(1, '=')
                    .append(std::to_string(injectedReplies(postCase.id).ok));
            failTest("injected frames: " + std::to_string(_answered.load()) + " of "
                     + std::to_string(expectedPosts()) + " POSTs answered, refusals missing:"
                     + (missing.empty() ? " none" : missing) + ", ok replies:" + okReplies);
            return;
        }
        WopiTestServer::timeout();
    }

    // Answer a POST by its code: "result=N" returns N ('#' starts a comment), "result=data"
    // echoes data, and named codes return scenario-specific replies.
    void answer(const std::shared_ptr<StreamSocket>& socket, const std::string& code,
                const std::optional<std::string>& data = std::nullopt)
    {
        ++_answered;
        if (_scenario == Scenario::Multipart || _scenario == Scenario::KitFrame)
        {
            const PostCase* postCase = findPostCase(code);
            LOK_ASSERT_MESSAGE("unexpected code [" + code + ']', postCase);
            // Send a bogus id to verify wsd stamps the real request id over it.
            Poco::JSON::Object::Ptr body = new Poco::JSON::Object();
            body->set("id", "not-the-request");
            body->set("status", "ok");
            body->set("result", postCase->result);
            http::Response response(http::StatusCode::OK);
            response.setBody(JsonUtil::jsonToString(body), "application/json; charset=utf-8");
            socket->sendAndShutdown(response);
            return;
        }
        if (code == "http500")
        {
            // A valid result body: only the status check keeps it out of the cell.
            http::Response response(http::StatusCode::InternalServerError);
            response.setBody(replyBody("ok", 5), "application/json");
            socket->sendAndShutdown(response);
            return;
        }
        if (code == "http503deep")
        {
            // JSON wsd parses but nested past the AddIn's depth limit: forwarded as is, the
            // AddIn would cache it for the document's life.
            http::Response response(http::StatusCode::ServiceUnavailable);
            response.setBody(R"({"error":"busy","detail":)" + std::string(100, '[')
                                 + std::string(100, ']') + '}',
                             "application/json");
            socket->sendAndShutdown(response);
            return;
        }
        if (code == "http503text" || code == "http503badutf8")
        {
            // Not JSON: valid UTF-8 goes on as the error text, else wsd's own text (a UTF-16
            // surrogate, which only a strict check rejects).
            http::Response response(http::StatusCode::ServiceUnavailable);
            response.setBody(code == "http503text" ? std::string(k503Text)
                                                   : std::string("\xED\xA0\x80 down"),
                             "text/plain");
            socket->sendAndShutdown(response);
            return;
        }
        if (code == "slow")
        {
            // Return a non-200 JSON error body whose "error" string should reach the kit.
            http::Response response(http::StatusCode::ServiceUnavailable);
            response.setBody(replyBody("error", std::nullopt, "slow"), "application/json");
            socket->sendAndShutdown(response);
            return;
        }
        if (code == "nonjson")
        {
            http::Response response(http::StatusCode::OK);
            response.setBody("not json", "text/plain");
            socket->sendAndShutdown(response);
            return;
        }
        if (code.starts_with("big-"))
            return answerTooLarge(socket, code);

        // Serve plot replies: valid PNG for plot=null and plot=7, non-image bytes for plot_bad,
        // and oversized data for plot_big.
        if (code == "plot=null" || code == "plot=7" || code == "plot_bad" || code == "plot_big")
        {
            // 1x1 PNG image.
            std::string data = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAA"
                               "DUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==";
            if (code == "plot_bad")
                data = "aGVsbG8="; // "hello"
            else if (code == "plot_big")
                data = std::string(kSmallReplyCap + 512, 'A');
            Poco::JSON::Object::Ptr image = new Poco::JSON::Object();
            image->set("format", "png");
            image->set("data_b64", data);
            Poco::JSON::Array::Ptr images = new Poco::JSON::Array();
            images->add(image);
            Poco::JSON::Object::Ptr body = new Poco::JSON::Object();
            body->set("status", "ok");
            if (code == "plot=7")
                body->set("result", 7);
            else
                body->set("result", Poco::Dynamic::Var()); // an empty Var is written as null
            body->set("images", images);
            http::Response response(http::StatusCode::OK);
            response.setBody(JsonUtil::jsonToString(body), "application/json; charset=utf-8");
            socket->sendAndShutdown(response);
            return;
        }

        if (_scenario == Scenario::SharedServiceReset && _answered > kServiceResetFirst
            && _answered <= kServiceResetEdited)
        {
            // Shared POSTs run one at a time, matching _answered to request order.
            http::Response response(http::StatusCode::OK);
            response.setBody(replyBody("error", std::nullopt, "NameError",
                                       _answered == kServiceResetFirst + 1),
                             "application/json; charset=utf-8");
            socket->sendAndShutdown(response);
            return;
        }

        LOK_ASSERT(code.starts_with("result="));
        std::string value = code.substr(7, code.find('#') == std::string::npos
                                               ? std::string::npos
                                               : code.find('#') - 7);
        if (value == "data")
        {
            LOK_ASSERT(data.has_value());
            value = data.value_or("null");
        }
        // SharedServiceReset: mark the first rerun reply with session_reset again.
        const bool resetAgain = _scenario == Scenario::SharedServiceReset
                                && _answered == kServiceResetEdited + 1;
        const Poco::Dynamic::Var parsed = Poco::JSON::Parser().parse(value);
        http::Response response(http::StatusCode::OK);
        response.setBody(replyBody("ok", parsed, std::nullopt, resetAgain),
                         "application/json; charset=utf-8");
        socket->sendAndShutdown(response);
    }

    /// Answers \p count POSTs (all, also later ones, if 0) on websrv_poll, the sockets'
    /// thread. POSTs not yet arrived are answered when they arrive.
    void releaseHeld(std::size_t count)
    {
        COOLWSD::getWebServerPoll()->addCallback(
            [this, count]()
            {
                _releaseAll = _releaseAll || count == 0;
                _toRelease += count;
                while (!_held.empty() && (_releaseAll || _toRelease > 0))
                {
                    auto [socket, code] = std::move(_held.front());
                    _held.erase(_held.begin());
                    answerHeldOrNew(socket, code);
                }
            });
    }

    /// Answers the POST if a release covers it; returns false to keep holding it.
    bool answerHeldOrNew(const std::shared_ptr<StreamSocket>& socket, const std::string& code)
    {
        if (!_releaseAll && _toRelease == 0)
            return false;
        if (!_releaseAll)
            --_toRelease;
        answer(socket, code);
        return true;
    }

    // Release the held slow POST kSlowAnswer after it is first seen held (main thread).
    void answerSlowWhenDue()
    {
        if (!_slowHeld)
            return;
        const auto now = std::chrono::steady_clock::now();
        if (!_slowSeen)
        {
            _slowSeen = now;
            return;
        }
        if (now - *_slowSeen < kSlowAnswer)
            return;
        _slowHeld = false;
        COOLWSD::getWebServerPoll()->addCallback(
            [this]()
            {
                for (auto it = _held.begin(); it != _held.end(); ++it)
                    if (it->second == "slow")
                    {
                        answer(it->first, it->second);
                        _held.erase(it);
                        return;
                    }
            });
    }

    void answerTooLarge(const std::shared_ptr<StreamSocket>& socket, const std::string& code)
    {
        const std::string body
            = replyBody("ok", Poco::Dynamic::Var(std::string(kSmallReplyCap, 'x')));
        if (code == "big-sized")
        {
            http::Response response(http::StatusCode::OK);
            response.setBody(body, "application/json");
            socket->sendAndShutdown(response);
            return;
        }
        // No Content-Length: the body ends when the connection closes.
        socket->send("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n"
                     + body);
        socket->asyncShutdown();
    }

    std::size_t expectedPosts() const
    {
        switch (_scenario)
        {
            case Scenario::Disabled:
            case Scenario::Refused: return 0;
            case Scenario::Load:
            case Scenario::TooLarge:
            case Scenario::InitScript:
            case Scenario::ViewClosed: return 1;
            case Scenario::ResponseTooLarge: return 2;
            case Scenario::Images: return 4;
            // Stages: 4 initial cells (A3 and A4 run separately by cell key), 4 on hard recalc,
            // and 2 after editing A1 (A1 and A2).
            case Scenario::SharedRerun: return 4 + 4 + 2;
            case Scenario::SharedOrder: return 3 + 3; // on load, then on hard recalc
            case Scenario::DocumentShared:
            case Scenario::SharedResetFails:
            case Scenario::SharedResetUnsupported:
            case Scenario::SharedResetForbidden: return 2; // no cell reruns
            case Scenario::SharedReset: return 2 + 2; // A1 and A2, then both again
            case Scenario::StartFails: return 2; // A2 and A4 (A1 and A3 fail before POST)
            case Scenario::IsolatedBesideShared: return 3; // A1, isolated request, A2
            case Scenario::ResetBehindQueued: return kInFlight + 1; // held isolated plus shared
            case Scenario::SharedServiceReset: return kServiceResetTotal;
            case Scenario::DocumentIsolated:
            case Scenario::IsolatedWithProperty:
            case Scenario::SharedWord:
            case Scenario::ResetReadOnly: return 1;
            case Scenario::ServiceErrors: return 7;
            case Scenario::QueueFifo: return kQueueTotal;
            case Scenario::CloseMidFlight: return kInFlight;
            case Scenario::Multipart: return std::size(kMultipartCases);
            case Scenario::KitFrame: return std::size(kKitFrameCases);
            case Scenario::QueuedDuplicate: return kInFlight + 1;
        }
        return 0;
    }

    // Start stage _stage of a shared scenario and return false when no stages remain.
    bool runStage()
    {
        switch (_scenario)
        {
            case Scenario::DocumentShared:
            case Scenario::SharedReset:
            case Scenario::SharedResetFails:
            case Scenario::SharedResetUnsupported:
            case Scenario::SharedResetForbidden:
                if (_stage == 0)
                {
                    enterPy(0, "A1", "result=1", "1");
                    enterPy(0, "A2", "result=2", "2");
                    recalc(0);
                    return true;
                }
                if (_stage == 1 && _scenario != Scenario::DocumentShared)
                {
                    // Send reset. SharedReset sends twice to trigger kind=busy while the first
                    // is held.
                    if (_scenario == Scenario::SharedResetForbidden)
                    {
                        // Narrow the KIT allowlist to another host. checkStage() restores it.
                        _savedAllowlist.emplace("KIT_HOST_ALLOWLIST");
                        ::setenv("KIT_HOST_ALLOWLIST", "192.0.2.1/32", 1);
                    }
                    sendCommand(0, "resetpythonsession");
                    if (_scenario == Scenario::SharedReset)
                        sendCommand(0, "resetpythonsession");
                    return true;
                }
                if (_stage == 2 && _scenario != Scenario::DocumentShared)
                {
                    // Round-trip through the kit after reset to catch unexpected recalc POSTs.
                    expectCell("A1", "1");
                    expectCell("A2", "2");
                    return true;
                }
                return false;
            case Scenario::SharedRerun:
                return runSharedRerunStage();
            case Scenario::StartFails:
                return runStartFailsStage();
            case Scenario::SharedServiceReset:
                return runServiceResetStage();
            case Scenario::IsolatedBesideShared:
                if (_stage > 0)
                    return false;
                // Service holds A1 until the isolated request arrives while A2 waits behind A1.
                enterPy(0, "A1", "result=1", "1");
                enterPy(0, "A2", "result=2", "2");
                recalc(0);
                return true;
            case Scenario::ResetReadOnly:
                if (_stage == 0)
                {
                    enterPy(0, "A1", "result=1", "1");
                    recalc(0);
                    return true;
                }
                if (_stage == 1)
                {
                    // Open a read-only view. onViewLoaded() sends the reset from it.
                    addWebSocket();
                    sendCommand(1, "load url=" + getWopiSrc());
                    return true;
                }
                return false;
            case Scenario::ResetBehindQueued:
                if (_stage == 0)
                {
                    goToCell(0, "A1");
                    sendCommand(0, "uno .uno:EnterString "
                                   "{\"StringName\":{\"type\":\"string\",\"value\":\"x\"}}");
                    sendBehindQueued();
                    return true;
                }
                if (_stage == 1)
                {
                    // Shared request has no session yet. A cell read after reset confirms wsd
                    // processed it.
                    sendCommand(0, "resetpythonsession");
                    expectCell("A1", "x");
                    return true;
                }
                // Stage 2: checkStage() released held requests. Reset now follows the shared one.
                return _stage == 2;
            case Scenario::SharedOrder:
                if (_stage > 1)
                    return false;
                // Loaded cells start dirty. F9 evaluates them now.
                if (_stage == 0)
                    recalc(0);
                else
                    hardRecalc(0);
                for (std::size_t row = 1; row <= 3; ++row)
                    expectCell(cellName(row), std::to_string(row));
                return true;
            default:
                return false;
        }
    }

    bool runSharedRerunStage()
    {
        if (_stage == 0)
        {
            enterPy(0, "A1", "result=1", "1");
            enterPyRef(0, "A2", "result=data", "A1", "1");
            enterPy(0, "A3", "result=5", "5");
            enterPy(0, "A4", "result=5", "5");
            recalc(0);
            return true;
        }
        if (_stage == 1)
        {
            hardRecalc(0); // nothing changed
            expectCell("A1", "1");
            expectCell("A2", "1");
            expectCell("A3", "5");
            expectCell("A4", "5");
            return true;
        }
        if (_stage == 2)
        {
            // A1 keeps showing 1, yet A2 should still rerun.
            enterPy(0, "A1", "result=1 # v2", "1");
            recalc(0);
            expectCell("A2", "1");
            return true;
        }
        return false;
    }

    bool runStartFailsStage()
    {
        switch (_stage)
        {
            case 0:
                // URL is malformed from load, causing start to throw before any shared POST.
                enterPy(0, "A1", "result=1", "#VALUE!");
                recalc(0);
                return true;
            case 1:
                sendCommand(0, "resetpythonsession");
                return true;
            case 2:
                // Hold A2 while A3 and reset queue behind it. Then malform the URL and release A2.
                setServiceUrl(helpers::getTestServerURI() + "/v1/execute");
                enterPy(0, "A2", "result=2", "2");
                enterPy(0, "A3", "result=3", "#VALUE!");
                recalc(0);
                return true;
            case 3:
                // Verify failed starts freed their slots.
                setServiceUrl(helpers::getTestServerURI() + "/v1/execute");
                enterPy(0, "A4", "result=4", "4");
                recalc(0);
                return true;
            default:
                return false;
        }
    }

    bool runServiceResetStage()
    {
        switch (_stage)
        {
            case 0:
                typeCell(0, "D1", "1");
                enterPy(0, "A1", "result=1", "1");
                enterPyRef(0, "A2", "result=data", "D1", "1");
                enterPyRef(0, "A3", "result=data#3", "D1", "1");
                recalc(0);
                return true;
            case 1:
                // Hold the first of A2/A3 until both reach wsd to keep one pending at reset.
                typeCell(0, "D1", "2");
                recalc(0);
                return true;
            case 2:
                // The pending cell finished with an error. F9 should rerun it.
                recalc(0);
                return true;
            case 3:
                // Round-trip through the kit to catch any unexpected extra POSTs or #BUSY! cells.
                expectCell("A1", "1");
                expectCell("A2", "2");
                expectCell("A3", "2");
                return true;
            default:
                return false;
        }
    }

    // Test whether server-side stage work has completed beyond cell readbacks.
    bool stageReady()
    {
        if (_scenario == Scenario::SharedServiceReset)
        {
            // Stage 1 waits for the first rerun POST. Stage 2 waits for all rerun replies.
            if (_stage == 1)
                return _postCount > kServiceResetEdited;
            return _stage != 2 || _answered == kServiceResetTotal;
        }
        if (_scenario == Scenario::StartFails)
        {
            if (_stage == 1)
                return _resetNoSessionSeen || _resetUnsupportedSeen; // checkStage() distinguishes
            return _stage != 2 || _resetUnsupportedSeen;
        }
        if (_scenario == Scenario::ResetBehindQueued)
        {
            if (_stage == 0)
                return _behindQueued && _postCount == kInFlight;
            std::lock_guard<std::mutex> lock(_postsMutex);
            return _stage != 2 || !_resets.empty();
        }
        if (_stage != 1)
            return true;
        if (_scenario == Scenario::SharedReset)
        {
            // Wait for kind=busy, reset completion, and both A1/A2 rerun replies.
            std::lock_guard<std::mutex> lock(_postsMutex);
            return _resetBusySeen && !_resets.empty() && _posts.size() == 4 && _answered == 4;
        }
        if (_scenario == Scenario::ResetReadOnly)
            return _resetReadOnlySeen;
        // Wait for the reset error before stage 2 reads cells back.
        if (_scenario == Scenario::SharedResetFails)
            return _resetFailedSeen;
        if (_scenario == Scenario::SharedResetUnsupported
            || _scenario == Scenario::SharedResetForbidden)
            return _resetUnsupportedSeen;
        return true;
    }

    // Join codes POSTed since the previous stage with '|', sorted unless ordered is true.
    std::string stagePosts(bool ordered)
    {
        std::vector<std::string> codes;
        {
            std::lock_guard<std::mutex> lock(_postsMutex);
            for (std::size_t i = _stagePostsFrom; i < _posts.size(); ++i)
                codes.push_back(_posts[i].first);
            _stagePostsFrom = _posts.size();
        }
        std::string joined;
        for (const std::string& code : codes)
            joined += (joined.empty() ? "" : "|") + code;
        TST_LOG(name(_scenario) << " stage " << _stage << " POSTs in order: " << joined);
        if (ordered)
            return joined;
        std::sort(codes.begin(), codes.end());
        joined.clear();
        for (const std::string& code : codes)
            joined += (joined.empty() ? "" : "|") + code;
        return joined;
    }

    // Verify POSTs and reset outcomes recorded for stage _stage.
    void checkStage()
    {
        switch (_scenario)
        {
            case Scenario::DocumentShared:
                LOK_ASSERT_EQUAL_STR("result=1|result=2", stagePosts(false));
                // Views should receive pythonsessionactive: once the shared session starts.
                LOK_ASSERT(_pythonSessionActiveSeen.load());
                break;
            case Scenario::SharedReset:
            case Scenario::SharedResetFails:
            case Scenario::SharedResetUnsupported:
            case Scenario::SharedResetForbidden:
            {
                const bool resetStage = _stage == 1;
                const bool again = resetStage && _scenario == Scenario::SharedReset;
                if (resetStage)
                    _savedAllowlist.reset(); // allow the close-time reset to reach the service
                {
                    std::lock_guard<std::mutex> lock(_postsMutex);
                    if (resetStage
                        && (_scenario == Scenario::SharedResetUnsupported
                            || _scenario == Scenario::SharedResetForbidden))
                        LOK_ASSERT(_resets.empty());
                    else if (resetStage)
                    {
                        // Expect one reset after the initial two runs.
                        LOK_ASSERT_EQUAL(static_cast<std::size_t>(1), _resets.size());
                        LOK_ASSERT_EQUAL(static_cast<std::size_t>(2), _resetsAfter.front());
                    }
                }
                LOK_ASSERT_EQUAL_STR((_stage == 0 || again) ? "result=1|result=2" : "",
                                     stagePosts(false));
                if (_scenario == Scenario::SharedReset
                    || _scenario == Scenario::SharedResetForbidden)
                    LOK_ASSERT(!_resetFailedSeen);
                if (_scenario == Scenario::SharedResetFails)
                    LOK_ASSERT(!_resetUnsupportedSeen);
                break;
            }
            case Scenario::SharedRerun:
                if (_stage < 2)
                {
                    // A2 should run after A1 (its data), while A3 and A4 run independently.
                    std::vector<std::string> order;
                    {
                        std::lock_guard<std::mutex> lock(_postsMutex);
                        for (std::size_t i = _stagePostsFrom; i < _posts.size(); ++i)
                            order.push_back(_posts[i].first);
                    }
                    const auto first = std::find(order.begin(), order.end(), "result=1");
                    const auto dependent = std::find(order.begin(), order.end(), "result=data");
                    LOK_ASSERT(first < dependent);
                    LOK_ASSERT_EQUAL_STR("result=1|result=5|result=5|result=data",
                                         stagePosts(false));
                }
                else
                    LOK_ASSERT_EQUAL_STR("result=1 # v2|result=data", stagePosts(true));
                break;
            case Scenario::SharedOrder:
                // Verify strict FIFO execution order matching Calc evaluation.
                LOK_ASSERT_EQUAL_STR("result=1|result=2|result=3", stagePosts(true));
                break;
            case Scenario::StartFails:
            {
                {
                    // Queued reset had no endpoint and should never reach the service.
                    std::lock_guard<std::mutex> lock(_postsMutex);
                    LOK_ASSERT(_resets.empty());
                }
                if (_stage == 1)
                {
                    LOK_ASSERT(_resetNoSessionSeen);
                    LOK_ASSERT(!_resetUnsupportedSeen);
                }
                LOK_ASSERT(!_resetFailedSeen);
                static constexpr std::array<std::string_view, 4> kStagePosts{ "", "", "result=2",
                                                                                "result=4" };
                LOK_ASSERT_EQUAL_STR(std::string(kStagePosts[_stage]), stagePosts(true));
                break;
            }
            case Scenario::ResetBehindQueued:
            {
                if (_stage == 1)
                {
                    // Reset should queue behind the shared request rather than fail with nosession.
                    LOK_ASSERT(!_resetNoSessionSeen);
                    {
                        std::lock_guard<std::mutex> lock(_postsMutex);
                        LOK_ASSERT(_resets.empty());
                    }
                    releaseHeld(0);
                }
                else if (_stage == 2)
                {
                    std::lock_guard<std::mutex> lock(_postsMutex);
                    LOK_ASSERT_EQUAL(kInFlight + 1, _resetsAfter.front());
                    LOK_ASSERT_EQUAL_STR("result=1", _posts.back().first);
                }
                LOK_ASSERT(!_resetFailedSeen);
                break;
            }
            case Scenario::SharedServiceReset:
                // Stage 1 finishes mid-rerun. Stage 2 checks the combined POSTs of stages 1 and 2.
                if (_stage == 0)
                    LOK_ASSERT_EQUAL_STR("result=1|result=data|result=data#3", stagePosts(false));
                else if (_stage == 2)
                    LOK_ASSERT_EQUAL_STR(
                        "result=1|result=data|result=data|result=data#3|result=data#3",
                        stagePosts(false));
                else if (_stage == 3)
                    LOK_ASSERT_EQUAL_STR("", stagePosts(false));
                break;
            case Scenario::IsolatedBesideShared:
                LOK_ASSERT(_besideAnswered);
                LOK_ASSERT_EQUAL_STR("result=1|result=9|result=2", stagePosts(true));
                break;
            case Scenario::ResetReadOnly:
            {
                {
                    std::lock_guard<std::mutex> lock(_postsMutex);
                    LOK_ASSERT(_resets.empty());
                }
                LOK_ASSERT_EQUAL_STR(_stage == 0 ? "result=1" : "", stagePosts(true));
                break;
            }
            default:
                break;
        }
    }

public:
    static const char* documentName(Scenario scenario)
    {
        switch (scenario)
        {
            case Scenario::Load: return "pythoncompute.ods";
            // pythoncompute.ods with the custom property PythonInitScript "import math".
            case Scenario::InitScript: return "pythoncompute-init.ods";
            // Documents with PythonSharedSession = true. pythoncompute-order.ods also has A1:A3.
            case Scenario::SharedOrder: return "pythoncompute-order.ods";
            case Scenario::SharedRerun:
            case Scenario::DocumentShared:
            case Scenario::IsolatedWithProperty:
            case Scenario::SharedWord:
            case Scenario::SharedReset:
            case Scenario::SharedResetFails:
            case Scenario::SharedResetUnsupported:
            case Scenario::StartFails:
            case Scenario::IsolatedBesideShared:
            case Scenario::ResetReadOnly:
            case Scenario::SharedResetForbidden:
            case Scenario::SharedServiceReset: return "pythoncompute-shared.ods";
            default: return "empty.ods";
        }
    }

    explicit UnitPythonCompute(Scenario scenario)
        : WopiTestServer(name(scenario), documentName(scenario))
        , _scenario(scenario)
    {
    }

    void configure(Poco::Util::LayeredConfiguration& config) override
    {
        WopiTestServer::configure(config);
        config.setBool("security.python_compute.enable", enabled());
        config.setInt("security.python_compute.timeout_secs", timeoutSecs());
        // The configuration is shared by every instance in this binary, so set every
        // scenario-specific key each time; otherwise one instance's value leaks into the next.
        int cap = kDefaultPayloadCap;
        if (_scenario == Scenario::TooLarge)
            cap = kSmallPayloadCap;
        else if (_scenario == Scenario::ResponseTooLarge || _scenario == Scenario::Images)
            cap = kSmallReplyCap;
        config.setInt("security.python_compute.max_payload_bytes", cap);
        // Forkit inherits one config snapshot from the first scenario, keeping kit in "document"
        // mode (honored only for documents with PythonSharedSession = true). Each scenario sets
        // wsd's own session mode in invokeWSDTest() before load.
        config.setString("security.python_compute.session", "document");
    }

    bool handleHttpRequest(const Poco::Net::HTTPRequest& request, std::istream& message,
                           const std::shared_ptr<StreamSocket>& socket) override
    {
        const Poco::URI reqUri(request.getURI());
        if (reqUri.getPath() == "/v1/session/reset")
        {
            if (UnitBase::get().isFinished())
                return false;
            LOK_ASSERT_MESSAGE("a session reset only for a shared session", sharedSession());
            LOK_ASSERT_EQUAL_STR("POST", request.getMethod());
            bool first = false;
            {
                std::lock_guard<std::mutex> lock(_postsMutex);
                first = _resets.empty();
                _resets.push_back(queryParameter(reqUri, "session_id"));
                _resetsAfter.push_back(_posts.size());
            }
            if (first && _scenario == Scenario::SharedResetFails)
            {
                http::Response response(http::StatusCode::ServiceUnavailable);
                response.setBody(replyBody("error", std::nullopt, "busy"), "application/json");
                socket->sendAndShutdown(response);
                return true;
            }
            if (first && _scenario == Scenario::SharedReset && !_releaseReset)
            {
                _heldReset = socket; // hold to make the second reset hit busy
                return true;
            }
            answerResetOk(socket);
            return true;
        }
        // SharedResetUnsupported POSTs to /v1/execute/.
        if (reqUri.getPath() != "/v1/execute" && reqUri.getPath() != "/v1/execute/")
            return WopiTestServer::handleHttpRequest(request, message, socket);

        // Ignore requests arriving from wsd after the test has already passed.
        if (UnitBase::get().isFinished())
            return false;

        LOK_ASSERT_EQUAL_STR("POST", request.getMethod());
        ++_postCount;
        // Fail immediately on extra POSTs rather than hanging on unsettled cells.
        LOK_ASSERT_MESSAGE("no more POSTs than the scenario expects",
                           _postCount <= expectedPosts());
        LOK_ASSERT_MESSAGE("at most 8 POSTs open at once",
                           _postCount - _answered <= kInFlight);
        const std::string sessionId = queryParameter(reqUri, "session_id");
        // Isolated requests sent alongside a shared session carry no session_id.
        const bool isolatedPost = mixesIsolated() && sessionId.empty();
        if (sharedSession() && !isolatedPost)
            LOK_ASSERT_MESSAGE("one POST open at a time in a shared session",
                               _postCount - _answered <= 1);

        std::ostringstream bodyStream;
        Poco::StreamCopier::copyStream(message, bodyStream);
        const std::string rawBody = bodyStream.str();

        const std::string& contentType = request.getContentType();
        LOK_ASSERT_MESSAGE("python compute POST must be multipart/form-data",
                           contentType.find("multipart/form-data") != std::string::npos);
        if (sharedSession() && !isolatedPost)
        {
            // session_id should be random hex ("cool-..."), never derived from _docKey.
            LOK_ASSERT_MESSAGE("session_id", sessionId.starts_with("cool-"));
            LOK_ASSERT_EQUAL(std::string::npos, sessionId.find("wopi"));
            std::lock_guard<std::mutex> lock(_postsMutex);
            LOK_ASSERT(!_docKey.empty());
            LOK_ASSERT_EQUAL(std::string::npos, sessionId.find(_docKey));
        }
        else
            LOK_ASSERT(reqUri.getQuery().find("session_id") == std::string::npos);
        LOK_ASSERT_MESSAGE("boundary=", contentType.find("boundary=") != std::string::npos);
        const auto parts = parseMultipartExecute(contentType, rawBody);
        LOK_ASSERT_MESSAGE("multipart parse", parts);
        auto boundaryOpt = extractMultipartBoundary(contentType);
        LOK_ASSERT(boundaryOpt);
        const std::string marker = "--" + *boundaryOpt;
        LOK_ASSERT_MESSAGE("boundary marker not inside meta part",
                           parts->meta.find(marker) == std::string::npos);
        LOK_ASSERT_MESSAGE("boundary marker not inside code part",
                           parts->code.find(marker) == std::string::npos);
        if (parts->hasData)
            LOK_ASSERT_MESSAGE("boundary marker not inside data part",
                               parts->data.find(marker) == std::string::npos);
        if (parts->hasInitScript)
            LOK_ASSERT_MESSAGE("boundary marker not inside init_script part",
                               parts->initScript.find(marker) == std::string::npos);
        // Only a document with a PythonInitScript property sends one, right after the code.
        if (_scenario == Scenario::InitScript)
        {
            LOK_ASSERT(parts->hasInitScript);
            LOK_ASSERT_EQUAL_STR("import math", parts->initScript);
            LOK_ASSERT_EQUAL_STR("text/plain; charset=utf-8", parts->initScriptType);
            LOK_ASSERT_MESSAGE("part order", parts->order.starts_with("meta,code,init_script"));
        }
        else
            LOK_ASSERT(!parts->hasInitScript);
        Poco::JSON::Object::Ptr metaObj;
        LOK_ASSERT(JsonUtil::parseJSON(parts->meta, metaObj) && metaObj);
        std::string requestId;
        LOK_ASSERT(JsonUtil::findJSONValue(metaObj, "id", requestId));
        // Meta should contain only the request id and the configured script timeout.
        LOK_ASSERT_EQUAL(static_cast<std::size_t>(2), metaObj->size());
        Poco::Int64 timeoutMs = 0;
        LOK_ASSERT(JsonUtil::findJSONValue(metaObj, "timeout_ms", timeoutMs));
        LOK_ASSERT_EQUAL(static_cast<Poco::Int64>(timeoutSecs()) * 1000, timeoutMs);
        const std::string& code = parts->code;
        const std::optional<std::string> data =
            parts->hasData ? std::optional<std::string>(parts->data) : std::nullopt;

        // session_id belongs in the URL query only, never in meta.
        LOK_ASSERT(!metaObj->has("session_id"));
        LOK_ASSERT(!metaObj->has("init_script"));
        if (isolatedPost && _scenario == Scenario::IsolatedBesideShared)
        {
            LOK_ASSERT_EQUAL_STR("py-beside", requestId);
            LOK_ASSERT_EQUAL_STR("result=9", code);
        }
        {
            std::lock_guard<std::mutex> lock(_postsMutex);
            _posts.emplace_back(code, sessionId);
        }

        if (_scenario == Scenario::Multipart)
        {
            // Each part should have its expected Content-Type and no transfer encoding.
            LOK_ASSERT_EQUAL_STR("application/json", parts->metaType);
            LOK_ASSERT_EQUAL_STR("text/plain; charset=utf-8", parts->codeType);
            if (parts->hasData)
                LOK_ASSERT_EQUAL_STR("application/json", parts->dataType);
            LOK_ASSERT_MESSAGE("no Content-Transfer-Encoding in form-data parts",
                               !parts->transferEncoding);
            LOK_ASSERT_EQUAL_STR(parts->hasData ? "meta,code,data" : "meta,code", parts->order);
        }
        if (_scenario == Scenario::Multipart || _scenario == Scenario::KitFrame)
        {
            // Match each POST by code because HTTP requests may finish out of order.
            const PostCase* postCase = findPostCase(code);
            LOK_ASSERT_MESSAGE("unexpected code [" + code + ']', postCase);
            if (postCase->id.empty())
                LOK_ASSERT_MESSAGE("meta id", requestId.starts_with("py-"));
            else
                LOK_ASSERT_EQUAL_STR(postCase->id, requestId);
            if (postCase->hasGridData)
            {
                LOK_ASSERT(parts->hasData);
                Poco::JSON::Parser parser;
                const Poco::Dynamic::Var parsed = parser.parse(parts->data);
                LOK_ASSERT_MESSAGE("B1:B4 data is a JSON array",
                                   parsed.type() == typeid(Poco::JSON::Array::Ptr));
                Poco::JSON::Array::Ptr grid = parsed.extract<Poco::JSON::Array::Ptr>();
                LOK_ASSERT(grid);
                if (code == "result=mixed")
                {
                    // A bare value and the range: one bare item and one nested grid, not one
                    // list.
                    LOK_ASSERT_EQUAL(static_cast<std::size_t>(2), grid->size());
                    LOK_ASSERT_MESSAGE("bare 5 numeric", JsonUtil::get(grid, 0).isNumeric());
                    LOK_ASSERT_EQUAL(5.0, JsonUtil::getElement<double>(grid, 0));
                    grid = JsonUtil::getArray(grid, 1);
                    LOK_ASSERT_MESSAGE("B1:B4 nested after the bare value", grid);
                }
                // B1:B4 is a column: a list of one-cell rows.
                LOK_ASSERT_EQUAL(static_cast<std::size_t>(4), grid->size());
                std::vector<Poco::Dynamic::Var> cells;
                for (std::size_t i = 0; i < grid->size(); ++i)
                {
                    const Poco::JSON::Array::Ptr row = JsonUtil::getArray(grid, i);
                    LOK_ASSERT_MESSAGE("B" + std::to_string(i + 1) + " is a row", row);
                    LOK_ASSERT_EQUAL(static_cast<std::size_t>(1), row->size());
                    cells.push_back(JsonUtil::get(row, 0));
                }
                LOK_ASSERT_MESSAGE("B1 numeric", cells[0].isNumeric());
                LOK_ASSERT_EQUAL(0.1, cells[0].convert<double>());
                LOK_ASSERT_MESSAGE("B2 numeric", cells[1].isNumeric());
                LOK_ASSERT_EQUAL(1.5e+30, cells[1].convert<double>());
                LOK_ASSERT_MESSAGE("B3 string", cells[2].isString());
                LOK_ASSERT_EQUAL_STR("a\"b\\c\xC3\xA9", cells[2].convert<std::string>());
                LOK_ASSERT_MESSAGE("B4 string", cells[3].isString());
                LOK_ASSERT_EQUAL_STR("", cells[3].convert<std::string>());
            }
            else
            {
                LOK_ASSERT_EQUAL(!postCase->data.empty(), parts->hasData);
                LOK_ASSERT_EQUAL_STR(std::string(postCase->data), parts->data);
            }
        }
        if (_scenario == Scenario::QueuedDuplicate)
            LOK_ASSERT_MESSAGE("a queued id sent again is never POSTed", code != "result=10");
        if (_scenario == Scenario::ResponseTooLarge)
            LOK_ASSERT_MESSAGE("the request must fit the reply cap",
                               rawBody.size() < static_cast<std::size_t>(kSmallReplyCap));

        switch (_scenario)
        {
            case Scenario::CloseMidFlight:
                _held.emplace_back(socket, code); // never answered
                if (_postCount == kInFlight) // the 9th waits behind the 8
                    _phase = Phase::CloseView;
                break;
            case Scenario::QueueFifo:
                // One slot frees at a time, so the waiting requests go in the order they
                // came: ascending, as F9 interprets the column top down.
                if (_postCount > kInFlight)
                {
                    const int k = std::stoi(code.substr(7));
                    LOK_ASSERT(k > _lastQueued);
                    _lastQueued = k;
                }
                if (!answerHeldOrNew(socket, code))
                    _held.emplace_back(socket, code);
                if (_postCount == kQueueTotal)
                    releaseHeld(0);
                else if (_postCount >= kInFlight)
                    releaseHeld(1);
                break;
            case Scenario::ViewClosed:
                _held.emplace_back(socket, code); // answered once the view has closed
                _phase = Phase::CloseView;
                break;
            case Scenario::ResetBehindQueued:
                if (!answerHeldOrNew(socket, code)) // hold until reset is queued
                    _held.emplace_back(socket, code);
                break;
            case Scenario::ServiceErrors:
                if (code == "hang")
                    _held.emplace_back(socket, code); // wsd waits 1 s plus 5 s slack
                else if (code == "slow")
                {
                    _held.emplace_back(socket, code); // released after kSlowAnswer
                    _slowHeld = true;
                }
                else
                    answer(socket, code);
                break;
            case Scenario::QueuedDuplicate:
                // Hold all 8 slots, release one to start the queued 9th, keep the 9th held,
                // and release the other 7.
                _held.emplace_back(socket, code);
                if (_postCount == kInFlight)
                    releaseHeld(1);
                else if (_postCount == kInFlight + 1)
                    releaseHeld(kInFlight - 1);
                break;
            case Scenario::DocumentShared:
            case Scenario::StartFails:
            case Scenario::IsolatedBesideShared:
                if (_postCount == 1)
                {
                    // Hold the first POST until DocumentShared gets A2, StartFails queues reset,
                    // or IsolatedBesideShared gets its isolated request.
                    _held.emplace_back(socket, code);
                    _firstHeld = true;
                }
                else if (isolatedPost)
                {
                    // Isolated request should arrive before A1 finishes, without waiting behind A2.
                    LOK_ASSERT_EQUAL(static_cast<std::size_t>(0), _answered.load());
                    answer(socket, code);
                    _besideAnswered = true;
                    releaseHeld(0);
                }
                else
                    answer(socket, code);
                break;
            case Scenario::SharedServiceReset:
                if (_postCount == kServiceResetFirst + 1)
                {
                    _held.emplace_back(socket, code);
                    _firstHeld = true;
                }
                else
                    answer(socket, code, data);
                break;
            default:
                answer(socket, code, data);
                break;
        }
        return true;
    }

    bool onDocumentLoaded(const std::string& message) override
    {
        TST_LOG("Python compute document loaded: [" << message << ']');
        switch (_scenario)
        {
            case Scenario::Load:
            case Scenario::InitScript:
                _expect.emplace_back("A1", "1");
                break;
            case Scenario::Disabled:
                enterPy(0, "A1", "result=1", "#VALUE!");
                break;
            case Scenario::TooLarge:
                // 8 bytes of code plus 24 of quoted data match the 32-byte cap exactly.
                enterPyWithArgs(0, "A1", "result=1", '"' + std::string(22, 'x') + '"', "1");
                // One extra byte of data exceeds the cap and should be refused without a POST.
                enterPyWithArgs(0, "A2", "result=2", '"' + std::string(23, 'x') + '"', "#VALUE!");
                recalc(0);
                break;
            case Scenario::Refused:
                enterPy(0, "A1", "result=1", "#VALUE!");
                break;
            case Scenario::Multipart:
                // A1 and A3 send code only. A2 and A4 also send range data.
                enterPy(0, "A1", "result=1#------CoolFormBoundary", "1");
                for (std::size_t i = 0; i < kGridCells.size(); ++i)
                    typeCell(0, "B" + std::to_string(i + 1), kGridCells[i]);
                enterPyWithArgs(0, "A2", "result=data", "B1:B4", "5");
                // Formula text: =PY("result=2 # q""b\cé"&CHAR(10)&"#").
                enterPy(0, "A3", "result=2 # q\"\"b\\c\xC3\xA9\"&CHAR(10)&\"#", "2");
                enterPyWithArgs(0, "A4", "result=mixed", "5;B1:B4", "10");
                recalc(0);
                break;
            case Scenario::KitFrame:
                // Inject frames directly into the broker without entering cells.
                injectKitRequests();
                break;
            case Scenario::QueuedDuplicate:
                injectQueuedDuplicate();
                break;
            case Scenario::SharedRerun:
            case Scenario::SharedOrder:
            case Scenario::DocumentShared:
            case Scenario::SharedReset:
            case Scenario::SharedResetFails:
            case Scenario::SharedResetUnsupported:
            case Scenario::StartFails:
            case Scenario::IsolatedBesideShared:
            case Scenario::ResetReadOnly:
            case Scenario::SharedResetForbidden:
            case Scenario::ResetBehindQueued:
            case Scenario::SharedServiceReset:
                runStage();
                break;
            case Scenario::DocumentIsolated:
            case Scenario::IsolatedWithProperty:
            case Scenario::SharedWord:
                enterPy(0, "A1", "result=1", "1");
                recalc(0);
                break;
            case Scenario::CloseMidFlight:
                // Fill the 8 slots; the 9th waits.
                for (std::size_t i = 1; i <= kInFlight + 1; ++i)
                    enterPy(0, cellName(i), "result=" + std::to_string(i), "");
                recalc(0);
                return true; // no cells are read back
            case Scenario::QueueFifo:
                // 1..8 in flight, 9..12 wait.
                for (std::size_t i = 1; i <= kQueueTotal; ++i)
                    enterPy(0, cellName(i), "result=" + std::to_string(i), std::to_string(i));
                recalc(0);
                break;
            case Scenario::ResponseTooLarge:
                enterPy(0, "A1", "big-sized", "#VALUE!");
                enterPy(0, "A2", "big-unsized", "#VALUE!");
                recalc(0);
                break;
            case Scenario::Images:
                {
                    // Clear transient errors recorded by earlier scenarios.
                    std::lock_guard<std::mutex> lock(TransientErrorsMutex);
                    TransientErrors.clear();
                }
                // Image cells should display empty text even when the reply also carries a value.
                enterPy(0, "A1", "plot=null", "");
                enterPy(0, "A2", "plot=7", "");
                enterPy(0, "A3", "plot_bad", "#VALUE!");
                // Oversized image replies should fail with #VALUE!.
                enterPy(0, "A4", "plot_big", "#VALUE!");
                recalc(0);
                break;
            case Scenario::ServiceErrors:
                enterPy(0, "A1", "hang", "#VALUE!");
                enterPy(0, "A2", "http500", "#VALUE!");
                enterPy(0, "A3", "nonjson", "#VALUE!");
                enterPy(0, "A4", "http503deep", "#VALUE!");
                enterPy(0, "A5", "http503text", "#VALUE!");
                enterPy(0, "A6", "http503badutf8", "#VALUE!");
                enterPy(0, "A7", "slow", "#VALUE!");
                recalc(0);
                break;
            case Scenario::ViewClosed:
                addWebSocket(); // view 1 reads the result after view 0 closes
                sendCommand(1, "load url=" + getWopiSrc());
                return true; // typed in onViewLoaded
        }
        _phase = Phase::Check;
        return true;
    }

    bool onViewLoaded(const std::string& message) override
    {
        if (_scenario == Scenario::ResetReadOnly && message.find("views=2") != std::string::npos
            && !_readOnlyResetSent)
        {
            _readOnlyResetSent = true;
            sendCommand(1, "resetpythonsession");
            return true;
        }
        if (_scenario != Scenario::ViewClosed || message.find("views=2") == std::string::npos)
            return false;
        // Requests belong to the document. View 0 closes while held and view 1 reads the result.
        enterPy(0, "A1", "result=7", "7");
        recalc(0);
        _readView = 1;
        return true;
    }

    bool onFilterLOKitMessage(const std::shared_ptr<Message>& message) override
    {
        constexpr std::string_view prefix = "pythoncompute:";
        const std::string_view text(message->data().data(), message->size());
        if (!text.starts_with(prefix) || _phase == Phase::Done)
            return false;
        ++_kitRequests;
        const StringVector& tokens = message->tokens(); // first line only
        for (std::size_t i = 1; i < tokens.size(); ++i)
            if (tokens.equals(i, "shared=1"))
                _kitAskedShared = true;
        return false;
    }

    bool onFilterSendWebSocketMessage(std::string_view data, WSOpCode, bool, int&) override
    {
        if (data.starts_with("pythonsessionactive:"))
        {
            _pythonSessionActiveSeen = true;
            return false;
        }
        if (data.starts_with("error: cmd=resetpythonsession kind=failed"))
            _resetFailedSeen = true;
        if (data.starts_with("error: cmd=resetpythonsession kind=unsupported"))
            _resetUnsupportedSeen = true;
        if (data.starts_with("error: cmd=resetpythonsession kind=nosession"))
            _resetNoSessionSeen = true;
        if (data.starts_with("error: cmd=resetpythonsession kind=busy"))
        {
            _resetBusySeen = true;
            if (_scenario == Scenario::SharedReset)
                releaseHeldReset();
        }
        if (data.starts_with("error: cmd=resetpythonsession kind=readonly"))
            _resetReadOnlySeen = true;

        // ServiceErrors: a non-200 reaches the kit as wsd's own transient error, not the body.
        constexpr std::string_view resultPrefix = "pythoncomputeresult:";
        if (data.starts_with(resultPrefix))
        {
            Poco::JSON::Object::Ptr obj;
            if (!JsonUtil::parseJSON(data.substr(resultPrefix.size()), obj) || !obj)
                return false;
            const std::string id = obj->optValue<std::string>("id", "");
            const bool injected = !id.starts_with("py-");
            const std::string status = obj->optValue<std::string>("status", "");
            std::lock_guard<std::mutex> lock(TransientErrorsMutex);
            if (injected)
            {
                InjectedReplyCount& count = InjectedReplies[id];
                ++(status == "ok" ? count.ok : count.error);
            }
            if (status == "error" && obj->optValue<bool>("transient", false)
                && !obj->has("detail"))
            {
                const std::string error = obj->optValue<std::string>("error", "");
                TransientErrors.insert(error);
                if (injected)
                    InjectedErrors.emplace(id, error);
            }
            return false;
        }

        constexpr std::string_view prefix = "textselectioncontent:";
        // In a multi-test run the socket filter can reach an instance that already finished.
        if (!data.starts_with(prefix) || _phase != Phase::Check || !_querying)
            return false;

        const std::string text(Util::trimmed(data.substr(prefix.size())));
        const auto& [cell, expected] = _expect[_checked];
        TST_LOG("Cell " << cell << " is [" << text << ']');
        if (text != "#BUSY!") // still waiting for its result: read it again
        {
            LOK_ASSERT_EQUAL_STR(expected, text);
            ++_checked;
        }
        if (_resetProbe == ResetProbe::Read)
            _resetProbe = ResetProbe::Queued;
        _querying = false;
        return false;
    }

    void onDocBrokerAddSession(const std::string&,
                               const std::shared_ptr<ClientSession>& session) override
    {
        std::lock_guard<std::mutex> lock(_sessionMutex);
        if (!_session.lock())
            _session = session;
    }

    void onDocBrokerRemoveSession(const std::string&,
                                  const std::shared_ptr<ClientSession>&) override
    {
        if (_scenario == Scenario::ViewClosed && _phase == Phase::WaitViewGone)
            _viewGone = true;
    }

    void onDocBrokerCreate(const std::string& docKey) override
    {
        std::lock_guard<std::mutex> lock(_postsMutex);
        _docKey = docKey;
    }

    void onDocBrokerViewLoaded(const std::string&,
                               const std::shared_ptr<ClientSession>& session) override
    {
        std::lock_guard<std::mutex> lock(_postsMutex);
        if (_broker.expired())
            _broker = session->getDocumentBroker();
    }

    void configCheckFileInfo(const Poco::Net::HTTPRequest&,
                             Poco::JSON::Object::Ptr& fileInfo) override
    {
        // ResetReadOnly: make the second view read-only.
        if (_scenario == Scenario::ResetReadOnly && _checkFileInfoCount++ > 0)
            fileInfo->set("UserCanWrite", "false");
    }

    void onDocBrokerDestroy(const std::string& docKey) override
    {
        if (_phase == Phase::WaitReset)
            _brokerGone = true;
        if (_scenario != Scenario::CloseMidFlight || _phase != Phase::WaitDestroy)
            return;
        const auto elapsed = std::chrono::steady_clock::now() - _closedAt;
        TST_LOG("DocBroker [" << docKey << "] destroyed "
                              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed)
                              << " after the view closed");
        // A broker kept alive by its open POSTs would live until the HTTP timeout.
        LOK_ASSERT(elapsed < kPromptTeardown);
        // The queued request was dropped, not POSTed when the slots freed; no reply is owed,
        // the kit goes with the document.
        LOK_ASSERT_EQUAL(kInFlight, _postCount.load());
        finish("Python compute POSTs cancelled and queue dropped on document close");
    }

    void invokeWSDTest() override
    {
        switch (_phase)
        {
            case Phase::Load:
                break;
            case Phase::CloseView:
                if (_scenario == Scenario::CloseMidFlight)
                {
                    // Set before the close: onDocBrokerDestroy reads both.
                    _closedAt = std::chrono::steady_clock::now();
                    _phase = Phase::WaitDestroy; // the only view: the document closes
                }
                else
                    _phase = Phase::WaitViewGone;
                deleteSocketAt(0);
                return;
            case Phase::WaitViewGone:
                if (_viewGone)
                {
                    releaseHeld(0);
                    _phase = Phase::Check;
                }
                return;
            case Phase::WaitReset:
            {
                // Close-time reset runs on the web server poll and may arrive after teardown.
                if (!_brokerGone)
                    return;
                std::lock_guard<std::mutex> lock(_postsMutex);
                if (!sharedSession())
                {
                    // Isolated scenarios should send no reset.
                    LOK_ASSERT(_resets.empty());
                    LOK_ASSERT_EQUAL(expectedPosts(), _posts.size());
                    LOK_ASSERT(!_resetFailedSeen);
                    LOK_ASSERT(_resetNoSessionSeen);
                    // Views should never receive pythonsessionactive: without a shared session.
                    LOK_ASSERT(!_pythonSessionActiveSeen.load());
                    // Kit asks for shared only with the property. wsd keeps it isolated either way.
                    LOK_ASSERT_EQUAL(_scenario == Scenario::IsolatedWithProperty
                                         || _scenario == Scenario::SharedWord,
                                     _kitAskedShared.load());
                    finish(std::string(name(_scenario)) + ": no session, no reset");
                    return;
                }
                if (_resets.size() < expectedResets())
                    return;
                LOK_ASSERT_EQUAL(expectedResets(), _resets.size());
                // Every shared scenario ends on a shared POST.
                for (const std::string& resetId : _resets)
                    LOK_ASSERT_EQUAL_STR(_posts.back().second, resetId);
                LOK_ASSERT_EQUAL(expectedPosts(), _posts.size()); // no late POSTs
                finish(std::string(name(_scenario)) + ": session reset on close");
                return;
            }
            case Phase::Check:
                if (_scenario == Scenario::ServiceErrors)
                    answerSlowWhenDue();
                // Release the held POST only after the expected kit frames reached wsd, ensuring
                // later requests queued behind it before completion.
                if (_firstHeld && _kitRequests >= requestsBeforeRelease())
                {
                    _firstHeld = false;
                    if (_scenario == Scenario::IsolatedBesideShared)
                        sendIsolatedBeside(); // handleHttpRequest() releases A1
                    else if (_scenario == Scenario::StartFails)
                    {
                        sendCommand(0, "resetpythonsession");
                        _resetProbe = ResetProbe::Sent;
                    }
                    else
                        releaseHeld(0);
                }
                if (_resetProbe == ResetProbe::Queued)
                {
                    _resetProbe = ResetProbe::Released;
                    setServiceUrl(std::string(kMalformedUrl));
                    releaseHeld(0);
                }
                if (_besideSentAt && !_besideAnswered)
                    LOK_ASSERT_MESSAGE("the isolated request waited behind the shared one",
                                       std::chrono::steady_clock::now() - *_besideSentAt
                                           < kBesideWait);
                if (_querying)
                    return;
                if (_checked == _expect.size())
                {
                    if (_scenario == Scenario::KitFrame)
                    {
                        // Wait for broker processing, refusals, and POST replies.
                        if (_answered < expectedPosts() || !missingRefusals().empty())
                            return;
                        for (const PostCase& postCase : kKitFrameCases)
                            if (injectedReplies(postCase.id).ok == 0)
                                return;
                        // Each valid id should get one ok reply. Its in-flight duplicate gets none.
                        for (const PostCase& postCase : kKitFrameCases)
                        {
                            const InjectedReplyCount count = injectedReplies(postCase.id);
                            LOK_ASSERT_EQUAL_MESSAGE(postCase.id, static_cast<std::size_t>(1),
                                                     count.ok);
                            LOK_ASSERT_EQUAL_MESSAGE(postCase.id, static_cast<std::size_t>(0),
                                                     count.error);
                        }
                        for (const std::string& id : kRefused)
                        {
                            const InjectedReplyCount count = injectedReplies(id);
                            LOK_ASSERT_EQUAL_MESSAGE(id, static_cast<std::size_t>(1), count.error);
                            LOK_ASSERT_EQUAL_MESSAGE(id, static_cast<std::size_t>(0), count.ok);
                        }
                        std::lock_guard<std::mutex> lock(TransientErrorsMutex);
                        LOK_ASSERT_EQUAL(std::size(kRefused), InjectedErrors.size());
                        for (const std::string& id : kRefused)
                        {
                            const auto it = InjectedErrors.find(id);
                            LOK_ASSERT_MESSAGE(id, it != InjectedErrors.end());
                            LOK_ASSERT_MESSAGE(id, !it->second.empty());
                        }
                    }
                    if (_scenario == Scenario::QueuedDuplicate)
                    {
                        // Wait for all 8 slot replies before releasing the queued request,
                        // giving queue drains a chance to expose any queued duplicate.
                        if (!_queuedReleased)
                        {
                            for (std::size_t i = 1; i <= kInFlight; ++i)
                                if (injectedReplies("x-slot-" + std::to_string(i)).ok == 0)
                                    return;
                            _queuedReleased = true;
                            releaseHeld(1);
                            return;
                        }
                        // Wait for the queued request's reply.
                        if (_answered < expectedPosts() || injectedReplies(kQueuedId).ok == 0)
                            return;
                        // The dropped duplicate should receive no error reply. Any error reply
                        // arrives before the POST finishes.
                        const InjectedReplyCount count = injectedReplies(kQueuedId);
                        LOK_ASSERT_EQUAL(static_cast<std::size_t>(1), count.ok);
                        LOK_ASSERT_EQUAL(static_cast<std::size_t>(0), count.error);
                    }
                    if (sharedSession())
                    {
                        if (!stageReady())
                            return;
                        checkStage();
                        ++_stage;
                        if (runStage())
                            return;
                    }
                    LOK_ASSERT_EQUAL(expectedPosts(), _postCount.load());
                    if (closesDocument())
                    {
                        {
                            std::lock_guard<std::mutex> lock(_postsMutex);
                            // Every shared POST should share one session_id, skipping injected
                            // isolated POSTs.
                            for (const auto& post : _posts)
                                if (!mixesIsolated() || !post.second.empty())
                                    LOK_ASSERT_EQUAL_STR(_posts.back().second, post.second);
                        }
                        // Send reset in isolated scenarios to verify kind=nosession, then re-read
                        // a cell to flush view 0 before closing.
                        if (!sharedSession() && !_isolatedResetSent)
                        {
                            _isolatedResetSent = true;
                            sendCommand(0, "resetpythonsession");
                            const std::pair<std::string, std::string> last = _expect.back();
                            _expect.push_back(last);
                            return;
                        }
                        closeAndWaitReset();
                        return;
                    }
                    if (_scenario == Scenario::ServiceErrors)
                    {
                        std::lock_guard<std::mutex> lock(TransientErrorsMutex);
                        // The "error" string; else the body, if valid UTF-8; else wsd's text.
                        const std::string body500 = replyBody("ok", 5);
                        for (const std::string_view error :
                             { std::string_view("busy"), std::string_view(body500), k503Text,
                               std::string_view("Python compute HTTP 503") })
                            LOK_ASSERT_MESSAGE(std::string(error),
                                               TransientErrors.count(std::string(error)) == 1);
                        // The slow reply arrives past the script timeout but inside wsd's slack,
                        // delivering its error text instead of a request timeout.
                        LOK_ASSERT_MESSAGE("slow", TransientErrors.count("slow") == 1);
                    }
                    if (_scenario == Scenario::Images)
                    {
                        // Oversized image replies should report a transient error without leaking
                        // the image payload text.
                        std::lock_guard<std::mutex> lock(TransientErrorsMutex);
                        LOK_ASSERT(!TransientErrors.empty());
                        for (const std::string& error : TransientErrors)
                        {
                            LOK_ASSERT(!error.empty());
                            LOK_ASSERT_MESSAGE(error, error.find("data_b64") == std::string::npos);
                        }
                    }
                    finish(std::string(name(_scenario)) + ": cells as expected");
                    return;
                }
                _querying = true;
                if (_resetProbe == ResetProbe::Sent)
                    _resetProbe = ResetProbe::Read; // cell read sent after reset on the same socket
                goToCell(_readView, _expect[_checked].first);
                sendCommand(_readView, "gettextselection mimetype=text/plain;charset=utf-8");
                return;
            default:
                return;
        }

        // ClientPortNumber is assigned after configure(), so set the loopback
        // endpoint only once the WSD listener has its final port.
        auto& config = Poco::Util::Application::instance().config();
        config.setBool("security.python_compute.enable", enabled());
        config.setString("security.python_compute.session", sessionConfig());
        // Refused: port 1 on loopback has no listener.
        // SharedResetUnsupported: a trailing slash leaves no reset endpoint.
        // StartFails: malformed until its stage 2.
        if (_scenario == Scenario::Refused)
            setServiceUrl("http://127.0.0.1:1/v1/execute");
        else if (_scenario == Scenario::StartFails)
            setServiceUrl(std::string(kMalformedUrl));
        else
            setServiceUrl(helpers::getTestServerURI()
                          + (_scenario == Scenario::SharedResetUnsupported ? "/v1/execute/"
                                                                           : "/v1/execute"));
        _phase = Phase::WaitLoad;
        initWebsocket("/wopi/files/0?access_token=anything");
        sendCommand(0, "load url=" + getWopiSrc());
    }
};

UnitBase** unit_create_wsd_multi(void)
{
    using S = UnitPythonCompute::Scenario;
    // Load first: forkit keeps Load's config, and Disabled needs a kit forked with enable on.
    return new UnitBase*[31]{ new UnitPythonCompute(S::Load),
                              new UnitPythonCompute(S::Disabled),
                              new UnitPythonCompute(S::TooLarge),
                              new UnitPythonCompute(S::CloseMidFlight),
                              new UnitPythonCompute(S::QueueFifo),
                              new UnitPythonCompute(S::ResponseTooLarge),
                              new UnitPythonCompute(S::ViewClosed),
                              new UnitPythonCompute(S::ServiceErrors),
                              new UnitPythonCompute(S::Refused),
                              new UnitPythonCompute(S::Multipart),
                              new UnitPythonCompute(S::KitFrame),
                              new UnitPythonCompute(S::QueuedDuplicate),
                              new UnitPythonCompute(S::Images),
                              new UnitPythonCompute(S::InitScript),

                              // Shared session
                              new UnitPythonCompute(S::DocumentShared),
                              new UnitPythonCompute(S::SharedRerun),
                              new UnitPythonCompute(S::SharedOrder),
                              new UnitPythonCompute(S::DocumentIsolated),
                              new UnitPythonCompute(S::IsolatedWithProperty),
                              new UnitPythonCompute(S::SharedWord),
                              new UnitPythonCompute(S::IsolatedBesideShared),

                              // Shared session: reset
                              new UnitPythonCompute(S::SharedReset),
                              new UnitPythonCompute(S::ResetBehindQueued),
                              new UnitPythonCompute(S::SharedServiceReset),

                              // Error cases: session start and reset
                              new UnitPythonCompute(S::StartFails),
                              new UnitPythonCompute(S::SharedResetFails),
                              new UnitPythonCompute(S::SharedResetUnsupported),
                              new UnitPythonCompute(S::SharedResetForbidden),
                              new UnitPythonCompute(S::ResetReadOnly),
                              nullptr };
}

#else // !ENABLE_PYTHON_COMPUTE

/// The end-to-end test needs --enable-python-compute.
class UnitPythonComputeSkipped final : public UnitWSD
{
public:
    UnitPythonComputeSkipped()
        : UnitWSD("UnitPythonComputeSkipped")
    {
    }

    void invokeWSDTest() override
    {
        passTest("Python compute not built (needs --enable-python-compute)");
    }
};

UnitBase* unit_create_wsd(void) { return new UnitPythonComputeSkipped(); }

#endif

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
