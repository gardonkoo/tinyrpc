#include "tinyrpc/util/internal/lru_key_table.hpp"

#include <gtest/gtest.h>

#include <string>

namespace {

using tinyrpc::util::internal::LruKeyTable;

// The key coldest() names, or an empty string when it names nothing: every assertion in this
// file is about which entry is about to be dropped.
std::string coldest_key(LruKeyTable<int>& table) {
    const auto coldest = table.coldest();
    return coldest.has_value() ? (*coldest)->key : std::string();
}

TEST(LruKeyTableTest, RemembersTheOrderKeysWereTouched) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    LruKeyTable<int> table;
    (void)table.insert("a", 1);
    (void)table.insert("b", 2);
    (void)table.insert("c", 3);
    ASSERT_EQ(table.size(), 3U);
    // Inserting made each key the most recent, so the one inserted first is the coldest.
    EXPECT_EQ(coldest_key(table), "a");

    table.touch(*table.find("a"));
    EXPECT_EQ(coldest_key(table), "b");

    table.touch(*table.find("c"));
    EXPECT_EQ(coldest_key(table), "b");

    table.touch(*table.find("b"));
    EXPECT_EQ(coldest_key(table), "a");
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(LruKeyTableTest, HandlesBackTheEntryAKeyAlreadyHas) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    LruKeyTable<int> table;
    (void)table.insert("a", 1);
    // A bucket is not reset because its key came around again: a rate limiter that replaced the
    // bucket would hand every caller a fresh burst on its next call.
    (void)table.insert("a", 2);
    ASSERT_EQ(table.size(), 1U);
    const auto found = table.find("a");
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ((*found)->value, 1);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(LruKeyTableTest, APinnedEntryIsNotTheColdest) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    LruKeyTable<int> table;
    (void)table.insert("a", 1);
    (void)table.insert("b", 2);
    (void)table.insert("c", 3);
    ASSERT_EQ(coldest_key(table), "a");

    // "a" is the coldest but still in use, so the next eviction has to take the one behind it.
    table.pin(*table.find("a"));
    EXPECT_EQ(coldest_key(table), "b");

    table.pin(*table.find("b"));
    EXPECT_EQ(coldest_key(table), "c");

    // Everything is in use: there is nothing to drop, and the table is allowed to sit at its
    // ceiling until one of them is released.
    table.pin(*table.find("c"));
    EXPECT_FALSE(table.coldest().has_value());

    // A released entry is the most recently used one, because it was in use until this call.
    // Released first is therefore the first to be the coldest again, while the entries still
    // pinned stay out of the answer.
    table.unpin(*table.find("a"));
    ASSERT_EQ(coldest_key(table), "a");
    table.unpin(*table.find("b"));
    EXPECT_EQ(coldest_key(table), "a");
    table.unpin(*table.find("c"));
    EXPECT_EQ(coldest_key(table), "a");

    // And now that it is a candidate again, a normal eviction takes it.
    table.erase(*table.coldest());
    EXPECT_EQ(table.size(), 2U);
    EXPECT_EQ(coldest_key(table), "b");
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(LruKeyTableTest, PinningTwiceOrUnpinningTwiceKeepsTheEntryWhereItIs) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    LruKeyTable<int> table;
    (void)table.insert("a", 1);
    (void)table.insert("b", 2);
    table.pin(*table.find("a"));
    table.pin(*table.find("a"));
    EXPECT_EQ(coldest_key(table), "b");
    table.unpin(*table.find("a"));
    table.unpin(*table.find("a"));
    EXPECT_EQ(coldest_key(table), "b");
    // Touching the released entry puts it in front of the list it went back to.
    table.touch(*table.find("a"));
    EXPECT_EQ(coldest_key(table), "b");
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(LruKeyTableTest, ErasingOneKeyLeavesTheOthersFindable) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    LruKeyTable<int> table;
    (void)table.insert("a", 1);
    (void)table.insert("b", 2);
    (void)table.insert("c", 3);

    table.erase(*table.find("b"));
    EXPECT_EQ(table.size(), 2U);
    EXPECT_FALSE(table.find("b").has_value());
    const auto a = table.find("a");
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ((*a)->value, 1);
    const auto c = table.find("c");
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ((*c)->value, 3);
    EXPECT_EQ(coldest_key(table), "a");

    table.erase(*table.find("a"));
    table.erase(*table.find("c"));
    EXPECT_TRUE(table.empty());
    EXPECT_FALSE(table.coldest().has_value());
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(LruKeyTableTest, ErasingAPinnedEntryErasesItFromTheOtherList) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    LruKeyTable<int> table;
    (void)table.insert("a", 1);
    (void)table.insert("b", 2);
    table.pin(*table.find("a"));
    table.erase(*table.find("a"));
    EXPECT_EQ(table.size(), 1U);
    EXPECT_FALSE(table.find("a").has_value());
    EXPECT_EQ(coldest_key(table), "b");
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(LruKeyTableTest, AHandleStillNamesItsKeyAfterTheIndexGrows) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    // The index holds a view into the node that owns each key. Growing the index rehashes it and
    // moves every bucket, so this is the case where a view into the map's own storage would have
    // been dangling instead: the handle taken at the start is still readable and still the key
    // `find` returns after four thousand more insertions.
    LruKeyTable<int> table;
    const std::string first_key = "peer-10.0.0.1:the-address-that-arrived-first";
    const auto first = table.insert(first_key, 1);
    for (int i = 0; i < 4000; ++i) {
        (void)table.insert("peer-10.0." + std::to_string(i / 256) + "." + std::to_string(i % 256),
                           i);
    }
    EXPECT_EQ(first->key, first_key);
    // Until it is touched, the entry at the start of the file is the coldest of all of them.
    EXPECT_EQ(coldest_key(table), first_key);
    table.touch(first);
    EXPECT_EQ(coldest_key(table), "peer-10.0.0.0");

    const auto recalled = table.find(first_key);
    ASSERT_TRUE(recalled.has_value());
    EXPECT_EQ((*recalled)->value, 1);
    EXPECT_EQ((*recalled)->key, first_key);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(LruKeyTableTest, ForEachReachesEveryEntryWhateverListHoldsIt) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    LruKeyTable<int> table;
    (void)table.insert("a", 1);
    (void)table.insert("b", 2);
    (void)table.insert("c", 3);
    table.pin(*table.find("b"));

    int sum = 0;
    int seen = 0;
    table.for_each([&](LruKeyTable<int>::Entry& entry) {
        sum += entry.value;
        ++seen;
    });
    EXPECT_EQ(seen, 3);
    EXPECT_EQ(sum, 6);

    // A live knob reaches a pinned bucket and an unpinned one alike.
    table.for_each([](LruKeyTable<int>::Entry& entry) { entry.value *= 10; });
    int scaled = 0;
    table.for_each([&](const LruKeyTable<int>::Entry& entry) { scaled += entry.value; });
    EXPECT_EQ(scaled, 60);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

}  // namespace
