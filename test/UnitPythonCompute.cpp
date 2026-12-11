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
    static constexpr std::string_view k500Body = R"({"status":"ok","result":5})";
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
        bool hasGridData = false; // data is B1:B4, compared as parsed JSON values
    };
    static inline const PostCase kMultipartCases[]{
        // Code containing wsd's boundary prefix should still parse: the random suffix keeps the
        // boundary unique.
        { "result=1#------CoolFormBoundary", "", 1, "" },
        // B1:B4 grid data, compared as parsed JSON values.
        { "result=data", "", 5, "", true },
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

    // Build a kit frame with raw id and optional code and data parts.
    static std::string kitFrame(const std::string& id, const std::optional<std::string>& code,
                                const std::optional<std::string>& data = std::nullopt)
    {
        std::string frame = "pythoncompute: id=" + std::to_string(id.size());
        if (code)
            frame += " code=" + std::to_string(code->size());
        if (data)
            frame += " data=" + std::to_string(data->size());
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
        }
        return "UnitPythonCompute";
    }

    bool enabled() const { return _scenario != Scenario::Disabled; }

    // Get the script timeout sent in meta. ServiceErrors uses 1 s to time out quickly.
    int timeoutSecs() const { return _scenario == Scenario::ServiceErrors ? 1 : kTimeoutSecs; }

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
            // parts, missing newline, missing/empty/oversized/non-UTF-8 id, and a client meta part.
            sizes + " data=1" + parts, sizes + parts + "x",
            "pythoncompute: id=" + std::to_string(id.size()) + " code=x" + parts,
            sizes + "x" + parts,
            "pythoncompute: id=" + std::to_string(id.size())
                + " code=+" + std::to_string(code.size()) + parts,
            sizes + " other=1" + parts + "x", sizes + " code=1" + parts + "x",
            sizes + " id=1" + parts + "x", sizes,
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

    void answer(const std::shared_ptr<StreamSocket>& socket, const std::string& code)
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
            response.setBody(std::string(k500Body), "application/json");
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
            Poco::JSON::Object::Ptr body = new Poco::JSON::Object();
            body->set("status", "error");
            body->set("error", "slow");
            http::Response response(http::StatusCode::ServiceUnavailable);
            response.setBody(JsonUtil::jsonToString(body), "application/json");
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

        // "result=N" gives N.
        LOK_ASSERT(code.starts_with("result="));
        const std::string body = R"({"status":"ok","result":)" + code.substr(7) + '}';
        http::Response response(http::StatusCode::OK);
        response.setBody(body, "application/json; charset=utf-8");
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
            = R"({"status":"ok","result":")" + std::string(kSmallReplyCap, 'x') + "\"}";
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
            case Scenario::ViewClosed: return 1;
            case Scenario::ResponseTooLarge: return 2;
            case Scenario::Images: return 4;
            case Scenario::ServiceErrors: return 7;
            case Scenario::QueueFifo: return kQueueTotal;
            case Scenario::CloseMidFlight: return kInFlight;
            case Scenario::Multipart: return std::size(kMultipartCases);
            case Scenario::KitFrame: return std::size(kKitFrameCases);
            case Scenario::QueuedDuplicate: return kInFlight + 1;
        }
        return 0;
    }

public:
    explicit UnitPythonCompute(Scenario scenario)
        : WopiTestServer(name(scenario), scenario == Scenario::Load ? "pythoncompute.ods"
                                                                    : "empty.ods")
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
    }

    bool handleHttpRequest(const Poco::Net::HTTPRequest& request, std::istream& message,
                           const std::shared_ptr<StreamSocket>& socket) override
    {
        const Poco::URI reqUri(request.getURI());
        if (reqUri.getPath() != "/v1/execute")
            return WopiTestServer::handleHttpRequest(request, message, socket);

        // Ignore requests arriving from wsd after the test has already passed.
        if (UnitBase::get().isFinished())
            return false;

        LOK_ASSERT_MESSAGE("no POST may reach the service in this scenario",
                           expectedPosts() > 0);
        LOK_ASSERT_EQUAL_STR("POST", request.getMethod());
        ++_postCount;
        LOK_ASSERT_MESSAGE("at most 8 POSTs open at once",
                           _postCount - _answered <= kInFlight);

        std::ostringstream bodyStream;
        Poco::StreamCopier::copyStream(message, bodyStream);
        const std::string rawBody = bodyStream.str();

        const std::string& contentType = request.getContentType();
        LOK_ASSERT_MESSAGE("python compute POST must be multipart/form-data",
                           contentType.find("multipart/form-data") != std::string::npos);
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
                const auto arr = parsed.extract<Poco::JSON::Array::Ptr>();
                LOK_ASSERT(arr);
                LOK_ASSERT_EQUAL(static_cast<std::size_t>(4), arr->size());
                LOK_ASSERT_MESSAGE("B1 numeric", JsonUtil::get(arr, 0).isNumeric());
                LOK_ASSERT_EQUAL(0.1, JsonUtil::getElement<double>(arr, 0));
                LOK_ASSERT_MESSAGE("B2 numeric", JsonUtil::get(arr, 1).isNumeric());
                LOK_ASSERT_EQUAL(1.5e+30, JsonUtil::getElement<double>(arr, 1));
                LOK_ASSERT_MESSAGE("B3 string", JsonUtil::get(arr, 2).isString());
                LOK_ASSERT_EQUAL_STR("a\"b\\c\xC3\xA9",
                                     JsonUtil::getElement<std::string>(arr, 2));
                LOK_ASSERT_MESSAGE("B4 string", JsonUtil::get(arr, 3).isString());
                LOK_ASSERT_EQUAL_STR("", JsonUtil::getElement<std::string>(arr, 3));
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
            default:
                answer(socket, code);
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
                // A1 and A3 send code only. A2 also sends range data.
                enterPy(0, "A1", "result=1#------CoolFormBoundary", "1");
                for (std::size_t i = 0; i < kGridCells.size(); ++i)
                    typeCell(0, "B" + std::to_string(i + 1), kGridCells[i]);
                enterPyWithArgs(0, "A2", "result=data", "B1:B4", "5");
                // Formula text: =PY("result=2 # q""b\cé"&CHAR(10)&"#").
                enterPy(0, "A3", "result=2 # q\"\"b\\c\xC3\xA9\"&CHAR(10)&\"#", "2");
                recalc(0);
                break;
            case Scenario::KitFrame:
                // Inject frames directly into the broker without entering cells.
                injectKitRequests();
                break;
            case Scenario::QueuedDuplicate:
                injectQueuedDuplicate();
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
        if (_scenario != Scenario::ViewClosed || message.find("views=2") == std::string::npos)
            return false;
        // Requests belong to the document. View 0 closes while held and view 1 reads the result.
        enterPy(0, "A1", "result=7", "7");
        recalc(0);
        _readView = 1;
        return true;
    }

    bool onFilterSendWebSocketMessage(std::string_view data, WSOpCode, bool, int&) override
    {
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

    void onDocBrokerDestroy(const std::string& docKey) override
    {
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
            case Phase::Check:
                if (_scenario == Scenario::ServiceErrors)
                    answerSlowWhenDue();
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
                    LOK_ASSERT_EQUAL(expectedPosts(), _postCount.load());
                    if (_scenario == Scenario::ServiceErrors)
                    {
                        std::lock_guard<std::mutex> lock(TransientErrorsMutex);
                        // The "error" string; else the body, if valid UTF-8; else wsd's text.
                        for (const std::string_view error :
                             { std::string_view("busy"), k500Body, k503Text,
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
        // Refused: port 1 on loopback has no listener.
        config.setString("security.python_compute.url",
                         _scenario == Scenario::Refused
                             ? std::string("http://127.0.0.1:1/v1/execute")
                             : helpers::getTestServerURI() + "/v1/execute");
        _phase = Phase::WaitLoad;
        initWebsocket("/wopi/files/0?access_token=anything");
        sendCommand(0, "load url=" + getWopiSrc());
    }
};

UnitBase** unit_create_wsd_multi(void)
{
    using S = UnitPythonCompute::Scenario;
    // Load first: forkit keeps Load's config, and Disabled needs a kit forked with enable on.
    return new UnitBase*[14]{ new UnitPythonCompute(S::Load),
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
