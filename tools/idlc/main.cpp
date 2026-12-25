#include <cstddef>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/internal/generator.hpp"
#include "tinyrpc/idl/loader.hpp"
#include "tinyrpc/idl/schema.hpp"

namespace {

constexpr int EXIT_USAGE_ERROR = 2;
constexpr int EXIT_FAILURE_STATE = 1;

void print_usage(std::ostream& stream) {
    stream << "usage: idlc --input <file.idl> [--output <messages.hpp>]\n"
              "            [--client-output <client.hpp>] [--server-output <server.hpp>]\n"
              "            [--include <messages.hpp>] [--namespace <ns>]\n"
              "            [--guard <macro>] [--import-root <dir>]\n"
              "  --output         message structs, enums and codecs\n"
              "  --client-output  client stubs for every service\n"
              "  --server-output  server interface and dispatcher for every service\n"
              "  --include        message header included by the service headers\n"
              "                   (defaults to the base name of --output)\n"
              "  --import-root    only directory an import may resolve inside\n"
              "                   (defaults to --input's directory)\n"
              "  import \"x.idl\"; directives are resolved relative to --input's directory.\n";
}

bool write_file(const std::string& path, std::string_view content) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) {
        return false;
    }
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    return stream.good();
}

// Derives a stable include guard from the output file name so two generated
// headers do not clash.
std::string header_guard_for(std::string_view output_path) {
    std::string guard = "TINYRPC_GENERATED_";
    bool previous_underscore = true;
    for (char character : output_path) {
        const bool alphanumeric = (character >= 'a' && character <= 'z') ||
                                  (character >= 'A' && character <= 'Z') ||
                                  (character >= '0' && character <= '9');
        if (alphanumeric) {
            guard.push_back(static_cast<char>(
                character >= 'a' && character <= 'z' ? character - 'a' + 'A' : character));
            previous_underscore = false;
        } else if (!previous_underscore) {
            guard.push_back('_');
            previous_underscore = true;
        }
    }
    guard += "HPP_";
    return guard;
}

std::string file_name_of(std::string_view path) {
    const std::size_t separator = path.find_last_of("/\\");
    return std::string(separator == std::string_view::npos ? path : path.substr(separator + 1));
}

}  // namespace

int main(int argc, char** argv) {
    std::string input_path;
    std::string output_path;
    std::string client_output_path;
    std::string server_output_path;
    std::string include_name;
    std::string namespace_name;
    std::string guard;
    std::string import_root;

    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--help" || argument == "-h") {
            print_usage(std::cout);
            return 0;
        }
        if (argument == "--input" && index + 1 < argc) {
            input_path = argv[++index];
            continue;
        }
        if (argument == "--output" && index + 1 < argc) {
            output_path = argv[++index];
            continue;
        }
        if (argument == "--client-output" && index + 1 < argc) {
            client_output_path = argv[++index];
            continue;
        }
        if (argument == "--server-output" && index + 1 < argc) {
            server_output_path = argv[++index];
            continue;
        }
        if (argument == "--include" && index + 1 < argc) {
            include_name = argv[++index];
            continue;
        }
        if (argument == "--namespace" && index + 1 < argc) {
            namespace_name = argv[++index];
            continue;
        }
        if (argument == "--guard" && index + 1 < argc) {
            guard = argv[++index];
            continue;
        }
        if (argument == "--import-root" && index + 1 < argc) {
            import_root = argv[++index];
            continue;
        }
        std::cerr << "idlc: unknown or incomplete argument: " << argument << '\n';
        print_usage(std::cerr);
        return EXIT_USAGE_ERROR;
    }

    if (input_path.empty() ||
        (output_path.empty() && client_output_path.empty() && server_output_path.empty())) {
        print_usage(std::cerr);
        return EXIT_USAGE_ERROR;
    }
    if (include_name.empty() && !output_path.empty()) {
        include_name = file_name_of(output_path);
    }
    if ((!client_output_path.empty() || !server_output_path.empty()) && include_name.empty()) {
        std::cerr << "idlc: --client-output / --server-output require --include when no "
                     "--output is given\n";
        return EXIT_USAGE_ERROR;
    }

    tinyrpc::idl::Schema schema;
    tinyrpc::idl::LoaderOptions loader_options;
    loader_options.import_root = import_root;
    // Reads the root document and everything it imports, so a schema split across files
    // reaches the generator as one type set. Every import has to resolve below the root, so a
    // document passed in from elsewhere cannot pull in a file the caller never named.
    const tinyrpc::Expected<void> parsed =
        tinyrpc::idl::parse_idl_file(input_path, schema, loader_options);
    if (!parsed) {
        std::cerr << "idlc: " << input_path << ": " << tinyrpc::to_string(parsed.error()) << '\n';
        return EXIT_FAILURE_STATE;
    }

    ::tinyrpc::idl::internal::GeneratorOptions options;
    options.namespace_name = namespace_name;
    options.source_name = file_name_of(input_path);
    options.include_name = include_name;

    if (!output_path.empty()) {
        options.header_guard = guard.empty() ? header_guard_for(output_path) : guard;
        const tinyrpc::Expected<std::string> generated =
            ::tinyrpc::idl::internal::generate_header(schema, options);
        if (!generated) {
            std::cerr << "idlc: " << input_path
                      << ": code generation failed: " << tinyrpc::to_string(generated.error())
                      << '\n';
            return EXIT_FAILURE_STATE;
        }
        if (!write_file(output_path, generated.value())) {
            std::cerr << "idlc: cannot write " << output_path << '\n';
            return EXIT_FAILURE_STATE;
        }
    }

    if (!client_output_path.empty()) {
        options.header_guard = header_guard_for(client_output_path);
        const tinyrpc::Expected<std::string> generated =
            ::tinyrpc::idl::internal::generate_service_header(
                schema, options, ::tinyrpc::idl::internal::ServiceRole::Client);
        if (!generated) {
            std::cerr << "idlc: " << input_path
                      << ": client generation failed: " << tinyrpc::to_string(generated.error())
                      << '\n';
            return EXIT_FAILURE_STATE;
        }
        if (!write_file(client_output_path, generated.value())) {
            std::cerr << "idlc: cannot write " << client_output_path << '\n';
            return EXIT_FAILURE_STATE;
        }
    }

    if (!server_output_path.empty()) {
        options.header_guard = header_guard_for(server_output_path);
        const tinyrpc::Expected<std::string> generated =
            ::tinyrpc::idl::internal::generate_service_header(
                schema, options, ::tinyrpc::idl::internal::ServiceRole::Server);
        if (!generated) {
            std::cerr << "idlc: " << input_path
                      << ": server generation failed: " << tinyrpc::to_string(generated.error())
                      << '\n';
            return EXIT_FAILURE_STATE;
        }
        if (!write_file(server_output_path, generated.value())) {
            std::cerr << "idlc: cannot write " << server_output_path << '\n';
            return EXIT_FAILURE_STATE;
        }
    }
    return 0;
}
