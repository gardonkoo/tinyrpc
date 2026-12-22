#ifndef TINYRPC_HTTP2_GRPC_REFLECTION_SERVICE_HPP
#define TINYRPC_HTTP2_GRPC_REFLECTION_SERVICE_HPP

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/grpc_reflection.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http2 {

// How many services one answer may name. A reflection answer is a header-sized message read by a
// tool, and a service list past this is a directory listing rather than a catalogue.
inline constexpr std::size_t GRPC_REFLECTION_MAX_SERVICES = 512;

// How many files an endpoint may describe, and how large one may be. A descriptor set is generated
// output and it is also the largest thing reflection ever sends, so the budget is per file and the
// count is what keeps a deployment from turning the table into a general-purpose blob store.
inline constexpr std::size_t GRPC_REFLECTION_MAX_FILES = 256;
inline constexpr std::size_t GRPC_REFLECTION_MAX_FILE_BYTES = 1024U * 1024U;

// How many fully qualified names the table may index across all files, and how long a file name
// may be. The symbol table is what makes `file_containing_symbol` a lookup rather than a scan.
inline constexpr std::size_t GRPC_REFLECTION_MAX_SYMBOLS = 4096;
inline constexpr std::size_t GRPC_REFLECTION_MAX_FILENAME = 256;

// `grpc.reflection.v1alpha.ServerReflection` (and `v1`), answered from what this endpoint can
// actually serve and describe.
//
// Two tables, because a reflection client asks two kinds of question. The service list is what
// the route table implies -- `/pkg.Service/Method` means a service named `pkg.Service` -- plus
// whatever a deployment adds explicitly, which is how a gateway that installed one prefix route
// for a whole `RpcServer` reports the services that live behind it. Nothing is inferred about
// methods there: a client that asks what a service's methods are is asking for its descriptor,
// and that is the file table.
//
// The file table holds serialized `FileDescriptorProto` bytes exactly as the deployment generated
// them, so a descriptor is not re-encoded on the way out and cannot drift from the one the service
// was built against. Registering a file also indexes the names inside it, which is what
// `file_containing_symbol` needs: without that, answering a symbol query would mean walking every
// file per request.
//
// One message per stream. grpcurl and grpc-go both open the reflection stream, send one
// `ServerReflectionRequest` and half-close, so answering the one message and ending the stream is
// the exchange they expect; a client that keeps the stream open for a second question gets the
// first answer and an end of stream, which is a shape it already has to handle.
class GrpcReflection {
public:
    // One registered descriptor, and what its own bytes said about it.
    struct File {
        std::string name;
        std::string bytes;
        std::vector<std::string> dependencies;
        std::vector<std::string> symbols;
    };

    explicit GrpcReflection(const Http2Server* server = nullptr) : server_(server) {}

    // Registers both protocol versions. The object has to outlive the endpoint, since the routes
    // hold it, and it remembers the endpoint so the service list it reports is the one the
    // endpoint currently answers.
    //
    // Both routes answer on their first message rather than on half-close: grpcurl and grpc-go
    // keep the reflective stream open across requests, and a route that waited for the peer to
    // say the request was over would leave them waiting until the idle timeout.
    void attach(Http2Server& server) {
        server_ = &server;
        auto handler = [this](const GrpcRequest& request) { return handle(request); };
        server.route_after_first_message(std::string(GRPC_REFLECTION_V1ALPHA_PATH), handler);
        server.route_after_first_message(std::string(GRPC_REFLECTION_V1_PATH), std::move(handler));
    }

    // A service the route table cannot imply, such as one served by a prefix route.
    void add_service(std::string name) { explicit_.push_back(std::move(name)); }

    // The `host` a client sent, echoed in `valid_host`. Empty by default, which tells a client
    // this server is the one it asked rather than redirecting it anywhere.
    void set_valid_host(std::string host) { valid_host_ = std::move(host); }

    // Registers one serialized `FileDescriptorProto`. The bytes are read once, for their package,
    // their dependencies and the names they declare, and then kept as they arrived; anything this
    // layer cannot parse is refused instead of stored half-indexed. Registering a name twice
    // replaces the entry, which is what a deployment re-registering after a rebuild expects, and
    // un-indexes the names the old bytes declared so a stale symbol does not outlive them.
    bool add_file(std::string name, std::string_view descriptor) {
        if (name.empty() || name.size() > GRPC_REFLECTION_MAX_FILENAME || descriptor.empty() ||
            descriptor.size() > GRPC_REFLECTION_MAX_FILE_BYTES) {
            return false;
        }
        const auto summary = read_file_descriptor_summary(descriptor);
        if (!summary) {
            return false;
        }
        const auto existing = by_name_.find(name);
        if (existing == by_name_.end() && files_.size() >= GRPC_REFLECTION_MAX_FILES) {
            return false;
        }
        if (existing != by_name_.end() && symbol_count() - files_[existing->second].symbols.size() +
                                                  summary.value().symbols.size() >
                                              GRPC_REFLECTION_MAX_SYMBOLS) {
            return false;
        }
        if (existing == by_name_.end() &&
            symbol_count() + summary.value().symbols.size() > GRPC_REFLECTION_MAX_SYMBOLS) {
            return false;
        }
        File file;
        file.name = std::move(name);
        file.bytes.assign(descriptor);
        file.dependencies = summary.value().dependencies;
        file.symbols = summary.value().symbols;
        if (existing != by_name_.end()) {
            File& previous = files_[existing->second];
            for (const std::string& symbol : previous.symbols) {
                by_symbol_.erase(symbol);
            }
            previous = std::move(file);
            for (const std::string& symbol : previous.symbols) {
                by_symbol_[symbol] = existing->second;
            }
            return true;
        }
        const std::size_t index = files_.size();
        by_name_[file.name] = index;
        for (const std::string& symbol : file.symbols) {
            // First registration wins a contested name: a duplicate symbol across files is a
            // deployment that generated two versions of the same schema, and the one already
            // indexed is the one a client is already talking to.
            by_symbol_.insert(std::make_pair(symbol, index));
        }
        files_.push_back(std::move(file));
        return true;
    }

    const Http2Server* server() const noexcept { return server_; }

    std::size_t file_count() const noexcept { return files_.size(); }

    std::size_t symbol_count() const noexcept { return by_symbol_.size(); }

    const File* file(std::string_view name) const {
        const auto found = by_name_.find(std::string(name));
        return found == by_name_.end() ? nullptr : &files_[found->second];
    }

    const File* file_for_symbol(std::string_view symbol) const {
        const auto found = by_symbol_.find(std::string(symbol));
        return found == by_symbol_.end() ? nullptr : &files_[found->second];
    }

    // Sorted and deduplicated: the route table's services and the explicit ones, in one order a
    // client can compare against a list it already has.
    std::vector<std::string> services() const {
        std::vector<std::string> names =
            server_ == nullptr ? std::vector<std::string>{} : server_->service_names();
        names.insert(names.end(), explicit_.begin(), explicit_.end());
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        if (names.size() > GRPC_REFLECTION_MAX_SERVICES) {
            names.resize(GRPC_REFLECTION_MAX_SERVICES);
        }
        return names;
    }

    GrpcReply handle(const GrpcRequest& request) const {
        GrpcReply reply;
        const auto parsed = parse_reflection_request(BufferView(request.message));
        if (!parsed) {
            reply.status = GrpcStatus::InvalidArgument;
            reply.status_message = "a ServerReflectionRequest asks exactly one question";
            return reply;
        }
        ReflectionResponse response;
        response.valid_host = valid_host_;
        // The request as it arrived, echoed inside the answer: the protocol wants the reply to be
        // attributable to the question, and copying the bytes says that without re-encoding a
        // message this layer has already parsed.
        response.original_request = request.message;
        answer(parsed.value(), response);
        const auto encoded = encode_reflection_response(response);
        if (!encoded) {
            // The answer did not fit the budget. An error answer is small and says why, which is
            // more use to a client than a call failed with no message.
            reply.status = GrpcStatus::Ok;
            ReflectionResponse failure;
            failure.valid_host = valid_host_;
            failure.original_request = request.message;
            failure.kind = ReflectionResponse::Kind::Error;
            failure.error_code = static_cast<int>(GrpcStatus::ResourceExhausted);
            failure.error_message = "the reflection answer does not fit this endpoint's budget";
            const auto fallback = encode_reflection_response(failure);
            if (!fallback) {
                reply.status = GrpcStatus::ResourceExhausted;
                reply.status_message = "reflection answer too large";
                return reply;
            }
            reply.message = fallback.value();
            return reply;
        }
        reply.message = encoded.value();
        return reply;
    }

private:
    static void set_error(ReflectionResponse& response, GrpcStatus code, std::string message) {
        response.kind = ReflectionResponse::Kind::Error;
        response.error_code = static_cast<int>(code);
        response.error_message = std::move(message);
    }

    // The file the query named, plus the files it depends on, dependencies first: a client that
    // indexes what it receives in order then has the types before the file that uses them. A
    // dependency the deployment never registered is left out rather than invented, and the walk is
    // bounded by the file budget so a cycle -- which a real descriptor set cannot have -- cannot
    // make this loop.
    void collect(const File& start, std::vector<std::string>& out,
                 std::vector<std::string>& visited) const {
        if (std::find(visited.begin(), visited.end(), start.name) != visited.end()) {
            return;
        }
        visited.push_back(start.name);
        for (const std::string& dependency : start.dependencies) {
            const File* next = file(dependency);
            if (next != nullptr) {
                collect(*next, out, visited);
            }
        }
        out.push_back(start.bytes);
    }

    void answer_descriptors(const File& found, ReflectionResponse& response) const {
        std::vector<std::string> visited;
        collect(found, response.file_descriptor_proto, visited);
        response.kind = ReflectionResponse::Kind::FileDescriptors;
    }

    void answer(const ReflectionRequest& request, ReflectionResponse& response) const {
        switch (request.query) {
            case ReflectionQuery::ListServices:
                response.kind = ReflectionResponse::Kind::ListServices;
                response.services = services();
                return;
            case ReflectionQuery::FileByFilename: {
                const File* found = file(request.argument);
                if (found == nullptr) {
                    set_error(response, GrpcStatus::NotFound,
                              "this endpoint describes no file named " + request.argument);
                    return;
                }
                answer_descriptors(*found, response);
                return;
            }
            case ReflectionQuery::FileContainingSymbol: {
                const File* found = file_for_symbol(request.argument);
                if (found == nullptr) {
                    set_error(response, GrpcStatus::NotFound,
                              "this endpoint describes no symbol named " + request.argument);
                    return;
                }
                answer_descriptors(*found, response);
                return;
            }
            case ReflectionQuery::FileContainingExtension:
            case ReflectionQuery::AllExtensionNumbersOfType:
                // Protobuf extensions are not modeled in this tree, so there is nothing to look
                // up: the answer says that rather than answering "not found", which would read as
                // a symbol the deployment forgot to register.
                set_error(response, GrpcStatus::Unimplemented,
                          "this endpoint does not model protobuf extensions");
                return;
            case ReflectionQuery::None:
                break;
        }
        // `parse_reflection_request` refuses a request with no query, so this is unreachable
        // rather than a fourth kind of answer.
        set_error(response, GrpcStatus::InvalidArgument,
                  "a ServerReflectionRequest asks exactly one question");
    }

    const Http2Server* server_ = nullptr;
    std::vector<std::string> explicit_;
    std::string valid_host_;
    std::vector<File> files_;
    std::map<std::string, std::size_t> by_name_;
    std::map<std::string, std::size_t> by_symbol_;
};

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_GRPC_REFLECTION_SERVICE_HPP
