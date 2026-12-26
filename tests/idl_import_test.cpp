#include "test_socket_compat.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/loader.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::to_string;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::parse_idl_file;
using tinyrpc::idl::resolve_import_path;
using tinyrpc::idl::resolve_import_path_within;
using tinyrpc::idl::Schema;

// A directory under the system temp dir, removed on destruction, so a failing case leaves
// nothing behind for the next run to trip over.
class Tree {
public:
    Tree() {
        static std::atomic<int> counter{0};
        path_ = std::filesystem::temp_directory_path() /
                ("tinyrpc_idl_import_" + std::to_string(tinyrpc::test::process_id()) + "_" +
                 std::to_string(counter.fetch_add(1)));
        std::filesystem::remove_all(path_);
        std::filesystem::create_directories(path_);
    }

    Tree(const Tree&) = delete;
    Tree& operator=(const Tree&) = delete;

    ~Tree() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    // The directory every write lands in, which is also the root a case passes explicitly.
    std::string root() const { return path_.string(); }

    // Writes `body` to `name` and answers the path the parser should be given.
    std::string write(std::string_view name, std::string_view body) const {
        const std::filesystem::path file = path_ / std::string(name);
        std::filesystem::create_directories(file.parent_path());
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        stream << body;
        stream.close();
        return file.string();
    }

private:
    std::filesystem::path path_;
};

TEST(IdlImportTest, ATypesDeclaredInAnImportedFileResolve) {
    const Tree tree;
    tree.write("base.idl", R"IDL(
package demo.split;

message Meta {
    optional string id = 1;
}
)IDL");
    const std::string root = tree.write("root.idl", R"IDL(
package demo.split;

import "base.idl";

message Request {
    required Meta meta = 1;
}
)IDL");

    Schema schema;
    const auto parsed = parse_idl_file(root, schema);
    ASSERT_TRUE(parsed) << to_string(parsed.error());
    ASSERT_EQ(schema.message_count(), 2U);

    const auto* request = schema.find_message("Request");
    ASSERT_NE(request, nullptr);
    ASSERT_EQ(request->field_count, 1U);
    ASSERT_NE(request->fields[0].message_type, nullptr);
    EXPECT_EQ(request->fields[0].message_type->name, "Meta");
}

TEST(IdlImportTest, ADiamondReadsTheSharedFileOnce) {
    const Tree tree;
    tree.write("base.idl", R"IDL(
package demo.split;

message Meta {
    optional string id = 1;
}
)IDL");
    tree.write("mid.idl", R"IDL(
package demo.split;

import "base.idl";

message Mid {
    optional Meta meta = 1;
}
)IDL");
    const std::string root = tree.write("root.idl", R"IDL(
package demo.split;

import "mid.idl";
import "base.idl";

message Request {
    required Mid mid = 1;
    optional Meta meta = 2;
}
)IDL");

    Schema schema;
    const auto parsed = parse_idl_file(root, schema);
    ASSERT_TRUE(parsed) << to_string(parsed.error());
    // base, mid, request: the shared document is merged once, not twice.
    EXPECT_EQ(schema.message_count(), 3U);
}

TEST(IdlImportTest, ACycleIsRefused) {
    const Tree tree;
    tree.write("a.idl", R"IDL(
package demo.split;

import "b.idl";

message A {
    optional int32 value = 1;
}
)IDL");
    const std::string root = tree.write("b.idl", R"IDL(
package demo.split;

import "a.idl";

message B {
    optional int32 value = 1;
}
)IDL");

    Schema schema;
    const auto parsed = parse_idl_file(root, schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_IMPORT_FAILED);
    EXPECT_EQ(schema.message_count(), 0U);
}

TEST(IdlImportTest, AMissingFileIsRefused) {
    const Tree tree;
    const std::string root = tree.write("root.idl", R"IDL(
package demo.split;

import "absent.idl";

message Request {
    optional int32 value = 1;
}
)IDL");

    Schema schema;
    const auto parsed = parse_idl_file(root, schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_IMPORT_FAILED);
}

TEST(IdlImportTest, TwoDocumentsThatDisagreeOnThePackageAreRefused) {
    const Tree tree;
    tree.write("other.idl", R"IDL(
package demo.other;

message Meta {
    optional string id = 1;
}
)IDL");
    const std::string root = tree.write("root.idl", R"IDL(
package demo.split;

import "other.idl";

message Request {
    optional Meta meta = 1;
}
)IDL");

    Schema schema;
    const auto parsed = parse_idl_file(root, schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_DUPLICATE_SYMBOL);
}

TEST(IdlImportTest, AnImportBelowADeclarationIsRefused) {
    const Tree tree;
    tree.write("base.idl", R"IDL(
package demo.split;

message Meta {
    optional string id = 1;
}
)IDL");
    const std::string root = tree.write("root.idl", R"IDL(
package demo.split;

message Request {
    optional string id = 1;
}

import "base.idl";
)IDL");

    Schema schema;
    const auto parsed = parse_idl_file(root, schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_SYNTAX_ERROR);
}

TEST(IdlImportTest, WithoutALoaderAnImportIsAnError) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.split;

import "base.idl";

message Request {
    optional int32 value = 1;
}
)IDL",
                                  schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_IMPORT_FAILED);
}

TEST(IdlImportTest, AChainDeeperThanTheLimitIsRefused) {
    const Tree tree;
    // One document per level, each importing the next: the depth cap is what stops a
    // pathological tree from turning into a stack overflow.
    constexpr int kDepth = 12;
    for (int level = 0; level < kDepth; ++level) {
        const std::string name = "level" + std::to_string(level) + ".idl";
        const std::string next = "level" + std::to_string(level + 1) + ".idl";
        const bool last = level + 1 == kDepth;
        std::string body = "package demo.split;\n\n";
        if (!last) {
            body += "import \"" + next + "\";\n\n";
        }
        body += "message Level" + std::to_string(level) + " {\n    optional int32 value = 1;\n}\n";
        tree.write(name, body);
    }

    Schema schema;
    const auto parsed = parse_idl_file(tree.write("chain.idl", R"IDL(
package demo.split;

import "level0.idl";
)IDL"),
                                       schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_IMPORT_FAILED);
    EXPECT_EQ(schema.message_count(), 0U);
}

TEST(IdlImportTest, APathIsResolvedAgainstTheImportingFile) {
    EXPECT_EQ(resolve_import_path("/tmp/proto/root.idl", "base.idl"), "/tmp/proto/base.idl");
    EXPECT_EQ(resolve_import_path("/tmp/proto/root.idl", "sub/base.idl"),
              "/tmp/proto/sub/base.idl");
    EXPECT_EQ(resolve_import_path("/tmp/proto/sub/root.idl", "../common.idl"),
              "/tmp/proto/common.idl");
    EXPECT_EQ(resolve_import_path("/tmp/proto/root.idl", "./base.idl"), "/tmp/proto/base.idl");
    EXPECT_EQ(resolve_import_path("/tmp/proto/root.idl", "/etc/base.idl"), "/etc/base.idl");
}

TEST(IdlImportTest, AResolvedImportIsConfinedToTheRoot) {
    EXPECT_EQ(resolve_import_path_within("/srv/idl/main.idl", "base.idl", "/srv/idl").value(),
              "/srv/idl/base.idl");
    EXPECT_EQ(
        resolve_import_path_within("/srv/idl/sub/main.idl", "../base.idl", "/srv/idl").value(),
        "/srv/idl/base.idl");
    // Climbing past the root is refused, though the join above would happily re-root it.
    EXPECT_EQ(
        resolve_import_path_within("/srv/idl/main.idl", "../../etc/passwd", "/srv/idl").error(),
        ErrorCode::IDL_IMPORT_FAILED);
    // A root is not a prefix: "/srv/idl" does not own "/srv/idl2".
    EXPECT_EQ(resolve_import_path_within("/srv/idl/main.idl", "../idl2/x.idl", "/srv/idl").error(),
              ErrorCode::IDL_IMPORT_FAILED);
    // An absolute request names a file the application never offered, whatever the root.
    EXPECT_EQ(resolve_import_path_within("/srv/idl/main.idl", "/etc/passwd", "/").error(),
              ErrorCode::IDL_IMPORT_FAILED);
}

TEST(IdlImportTest, AnAbsoluteImportIsRefused) {
    const Tree tree;
    const std::string entry = tree.write("root.idl", R"IDL(
package demo.escape;

import "/etc/passwd";

message Root {
    optional int32 value = 1;
}
)IDL");

    Schema schema;
    const auto parsed = parse_idl_file(entry, schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_IMPORT_FAILED);
    EXPECT_EQ(schema.message_count(), 0U);
}

TEST(IdlImportTest, AnImportThatClimbsOutOfTheRootIsRefused) {
    const Tree tree;
    // The target exists, so a loader that read whatever it was handed would produce a schema
    // here: this is the escape, not a missing file.
    tree.write("outside.idl", R"IDL(
package demo.escape;

message Outside {
    optional int32 value = 1;
}
)IDL");
    const std::string entry = tree.write("idl/root.idl", R"IDL(
package demo.escape;

import "../outside.idl";

message Root {
    required Outside outside = 1;
}
)IDL");

    // The default root is the entry file's directory, so "outside.idl" is one level too high up.
    Schema schema;
    const auto parsed = parse_idl_file(entry, schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_IMPORT_FAILED);
    EXPECT_EQ(schema.message_count(), 0U);
}

TEST(IdlImportTest, AnExplicitRootLetsATreeWiderThanOneDirectoryThrough) {
    const Tree tree;
    tree.write("common/base.idl", R"IDL(
package demo.wide;

message Base {
    optional int32 value = 1;
}
)IDL");
    const std::string entry = tree.write("service/main.idl", R"IDL(
package demo.wide;

import "../common/base.idl";

message Main {
    required Base base = 1;
}
)IDL");

    // The same document that the default root refuses loads once the caller says how wide the
    // tree is, which is the whole point of stating the root rather than inferring it.
    tinyrpc::idl::LoaderOptions options;
    options.import_root = tree.root();
    Schema schema;
    const auto parsed = parse_idl_file(entry, schema, options);
    ASSERT_TRUE(parsed) << std::string(to_string(parsed.error()));
    EXPECT_EQ(schema.message_count(), 2U);
    EXPECT_NE(schema.find_message("Main"), nullptr);
    EXPECT_NE(schema.find_message("Base"), nullptr);
}

}  // namespace
