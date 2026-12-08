#include "tinyrpc/util/buffer_view.hpp"

#include <cstdint>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

namespace {

using tinyrpc::BufferView;

TEST(BufferViewTest, ViewsLiteralStrings) {
    const BufferView view("tinyrpc");
    EXPECT_EQ(view.size(), 7U);
    EXPECT_FALSE(view.empty());
    EXPECT_EQ(view.as_string_view(), "tinyrpc");
    EXPECT_TRUE(view.equals("tinyrpc"));
    EXPECT_FALSE(view.equals("tiny"));
}

TEST(BufferViewTest, SubviewsAreClamped) {
    const BufferView view("tinyrpc");
    EXPECT_EQ(view.subview(0, 4).as_string_view(), "tiny");
    EXPECT_EQ(view.subview(3, 100).as_string_view(), "yrpc");
    EXPECT_EQ(view.subview(2).as_string_view(), "nyrpc");
    EXPECT_TRUE(view.first(0).empty());
    EXPECT_EQ(view.drop(4).as_string_view(), "rpc");
    EXPECT_TRUE(view.subview(100).empty());
    EXPECT_TRUE(view.subview(BufferView::NPOS).empty());
}

TEST(BufferViewTest, EmptyViewIsSafe) {
    const BufferView view;
    EXPECT_TRUE(view.empty());
    EXPECT_EQ(view.data(), nullptr);
    EXPECT_TRUE(view.subview(0).empty());
    EXPECT_TRUE(view.as_string_view().empty());
    EXPECT_TRUE(view.equals(BufferView()));
}

TEST(BufferViewTest, ComparesBytewise) {
    const std::uint8_t left[] = {0x00, 0x01, 0x7F, 0xFF};
    const std::uint8_t right[] = {0x00, 0x01, 0x7F, 0xFF};
    const std::uint8_t other[] = {0x00, 0x01, 0x7F, 0xFE};

    EXPECT_TRUE(BufferView(left, sizeof(left)).equals(BufferView(right, sizeof(right))));
    EXPECT_FALSE(BufferView(left, sizeof(left)).equals(BufferView(other, sizeof(other))));
    EXPECT_FALSE(BufferView(left, sizeof(left)).equals(BufferView(left, 2)));
}

TEST(BufferViewTest, AcceptsStringViewAndBytes) {
    const std::string text = "payload";
    const BufferView from_string{std::string_view(text)};
    EXPECT_EQ(from_string.size(), text.size());
    EXPECT_EQ(from_string.as_string_view(), text);

    const std::uint8_t bytes[] = {0xDE, 0xAD};
    const BufferView from_bytes(bytes, sizeof(bytes));
    EXPECT_EQ(from_bytes.size(), 2U);
    EXPECT_EQ(from_bytes[0], 0xDE);
    EXPECT_EQ(from_bytes[1], 0xAD);
}

}  // namespace
