#pragma once

// The door of fugue-helper --serve-http that every request goes through before its body is read (main.cpp serveHttp, and the upload
// test with the same door): the bearer key (else 401), the pod's idle clock and its refusal of new work while it is being ended
// (runpod_idle.h), and an upload chunk over the largest size refused (413) before its bytes are taken.

#include <cstdint>
#include <functional>
#include <string>

#include "httplib.h"
#include "json.hpp"
#include "runpod_idle.h"

namespace fugue_helper {

// Equal strings, in a time that does not tell where they differ.
inline bool sameBytes(const std::string &a, const std::string &b) {
    unsigned char diff = a.size() == b.size() ? 0 : 1;
    const size_t n = std::max(a.size(), b.size());
    for (size_t i = 0; i < n; ++i)
        diff |= static_cast<unsigned char>((i < a.size() ? a[i] : 0) ^ (i < b.size() ? b[i] : 0));
    return diff == 0;
}

// The operation a path names: "/fugue/v1/<op>" is <op>, "/fugue/v1/result/<job>/<i>" is "result", "/fugue/v1/blob/<sha>" is "blob", "/fugue/v1/preview/<job>" is "preview";
// empty for any other path.
inline std::string operationOf(const std::string &path) {
    const std::string root = "/fugue/v1/";
    if (path.compare(0, root.size(), root) != 0)
        return {};
    const std::string op = path.substr(root.size());
    return op.compare(0, 7, "result/") == 0 ? "result" : op.compare(0, 5, "blob/") == 0 ? "blob" : op.compare(0, 8, "preview/") == 0 ? "preview" : op;
}

inline void replyJson(httplib::Response &res, const nlohmann::json &body, int status) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

inline nlohmann::json gateError(const std::string &code, const std::string &message) { return {{"error", {{"code", code}, {"message", message}}}}; }

// `idle`: null off a pod. `activity`: told each keyed request's operation (for --idle-exit). `chunkMost`: the largest upload_chunk body.
// `chunkArrived`: told the upload id of each upload_chunk that passes, before its body is read (the upload is not idle while it arrives).
inline httplib::Server::HandlerWithResponse keyedGate(std::string key, IdleStop *idle, uint64_t chunkMost, std::function<void(const std::string &)> activity = nullptr,
                                                   std::function<void(const std::string &)> chunkArrived = nullptr) {
    return [key = std::move(key), idle, chunkMost, activity = std::move(activity), chunkArrived = std::move(chunkArrived)](const httplib::Request &req, httplib::Response &res) {
        const std::string given = req.get_header_value("Authorization");
        const std::string prefix = "Bearer ";
        if (given.compare(0, prefix.size(), prefix) != 0 || !sameBytes(given.substr(prefix.size()), key)) {
            replyJson(res, gateError("unauthorized", "a valid \"Authorization: Bearer <key>\" is required"), 401);
            return httplib::Server::HandlerResponse::Handled;
        }
        const std::string op = operationOf(req.path);
        if (activity) // --idle-exit (serve_flags.h): the same activity rule as the pod's
            activity(op);
        // A request that counts as activity restarts the idle clock; while the pod is being ended, new work is refused.
        if (idle && !idle->admit(op)) {
            replyJson(res, gateError("pod_ending", "this pod is being ended for being idle; start another"), 503);
            return httplib::Server::HandlerResponse::Handled;
        }
        if (op == "upload_chunk") {
            // A chunk says its length: without one (chunked encoding) the body would be read up to the server's 512 MB before the size check.
            const std::string length = req.get_header_value("Content-Length");
            if (length.empty()) {
                replyJson(res, gateError("upload_length_required", "a chunk needs a Content-Length"), 411);
                return httplib::Server::HandlerResponse::Handled;
            }
            if ((length.size() > 19 || length.find_first_not_of("0123456789") != std::string::npos || std::stoull(length) > chunkMost)) {
                replyJson(res, gateError("upload_too_large", "a chunk is at most " + std::to_string(chunkMost) + " bytes"), 413);
                return httplib::Server::HandlerResponse::Handled;
            }
            if (chunkArrived)
                chunkArrived(req.get_param_value("id"));
        }
        return httplib::Server::HandlerResponse::Unhandled;
    };
}

} // namespace fugue_helper
