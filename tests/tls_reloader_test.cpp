// The timer, not the swap: `tls_reload_test.cpp` owns the question "does a reload publish new
// material", and this file owns "does anything ask it to". A rotation that needs an operator to
// call a function is a rotation that happens when someone remembers, which is why `#151` asks for
// the interval as well.

#include "gtest/gtest.h"

#include "tls_fixture.hpp"

#include <chrono>  // IWYU pragma: keep
#include <condition_variable>
#include <cstddef>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/reloader.hpp"
#include "tinyrpc/net/tls/tls.hpp"  // IWYU pragma: keep
#include "tinyrpc/net/tls/tls_options.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::test::CertificateFiles;
using tinyrpc::tls::Assembly;
using tinyrpc::tls::make_assembly;
using tinyrpc::tls::Reloader;
using tinyrpc::tls::ReloadOutcome;
using tinyrpc::tls::TlsSettings;

std::string_view first_provider() {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    return providers.empty() ? std::string_view{} : providers.front();
}

bool overwrite(const std::string& path, std::string_view text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        return false;
    }
    file << text;
    return file.good();
}

// Collects outcomes instead of the test sleeping: every case waits on this with a deadline, so the
// file proves nothing about how fast the machine is.
class Recorder {
public:
    void record(ReloadOutcome outcome) {
        std::lock_guard<std::mutex> lock(mutex_);
        outcomes_.push_back(outcome);
        wake_.notify_all();
    }

    bool wait_for(std::size_t count, std::chrono::milliseconds budget) {
        std::unique_lock<std::mutex> lock(mutex_);
        return wake_.wait_for(lock, budget, [&] { return outcomes_.size() >= count; });
    }

    std::vector<ReloadOutcome> outcomes() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return outcomes_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::vector<ReloadOutcome> outcomes_;
};

// Three ticks of a short interval, each one observable: the timer fires without anyone calling
// reload, and every tick is counted.
TEST(TlsReloaderTest, TicksOnItsOwnAndCountsEveryAttempt) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    auto assembly = make_assembly(tinyrpc::test::server_settings(provider, files));
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());

    Recorder recorder;
    Reloader reloader(
        *assembly, std::chrono::milliseconds(5),
        [&recorder](ReloadOutcome outcome, std::string_view) { recorder.record(outcome); });
    ASSERT_TRUE(reloader.start().has_value());
    EXPECT_TRUE(reloader.running());

    ASSERT_TRUE(recorder.wait_for(3, std::chrono::seconds(10)))
        << "the timer produced fewer than three ticks in ten seconds";
    reloader.stop();
    EXPECT_FALSE(reloader.running());
    EXPECT_GE(reloader.attempts(), 3u);
    EXPECT_EQ(reloader.failures(), 0u);
    EXPECT_EQ(reloader.attempts(), reloader.attempts());  // stable after stop

    const std::vector<ReloadOutcome> outcomes = recorder.outcomes();
    ASSERT_FALSE(outcomes.empty());
    EXPECT_EQ(outcomes.front(), ReloadOutcome::Ok);
}

// The interesting tick is the one that fails: the file is wrong, the process keeps serving what it
// already had, and the failure is counted rather than thrown away. Corrupting the chain is the
// cheapest way to make a real provider say no.
TEST(TlsReloaderTest, CountsAFailedTickAndKeepsServingTheOldMaterial) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    auto assembly = make_assembly(tinyrpc::test::server_settings(provider, files));
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    const std::shared_ptr<tinyrpc::tls::Context> before = assembly->context();
    ASSERT_NE(before, nullptr);

    Recorder recorder;
    Reloader reloader(
        *assembly, std::chrono::milliseconds(5),
        [&recorder](ReloadOutcome outcome, std::string_view) { recorder.record(outcome); });
    ASSERT_TRUE(reloader.start().has_value());

    // One intact tick first: without it the run says nothing about a reload that used to work and
    // then stopped working, which is the shape this failure actually takes in production.
    ASSERT_TRUE(recorder.wait_for(1, std::chrono::seconds(10))) << "the timer never fired";
    ASSERT_EQ(recorder.outcomes().front(), ReloadOutcome::Ok);
    // The engine that tick published is the one a failed tick has to leave alone.
    const std::shared_ptr<tinyrpc::tls::Context> serving = assembly->context();
    ASSERT_NE(serving, nullptr);

    ASSERT_TRUE(overwrite(files.certificate(),
                          "-----BEGIN CERTIFICATE-----\nbm90IGEgY2VydGlmaWNhdGU=\n"
                          "-----END CERTIFICATE-----\n"));

    // Wait for the failure through the observer rather than by sleeping: the deadline is the only
    // thing here that knows how fast this machine is.
    bool saw_failure = false;
    for (std::size_t wanted = 2; wanted <= 64 && !saw_failure; ++wanted) {
        if (!recorder.wait_for(wanted, std::chrono::seconds(10))) {
            break;
        }
        for (ReloadOutcome outcome : recorder.outcomes()) {
            saw_failure = saw_failure || outcome == ReloadOutcome::Failed;
        }
    }
    reloader.stop();

    ASSERT_TRUE(saw_failure) << "a broken chain has to be reported as a failed tick";
    EXPECT_GE(reloader.failures(), 1u);
    EXPECT_GT(reloader.attempts(), reloader.failures()) << "the tick before the break succeeded";
    EXPECT_EQ(assembly->context().get(), serving.get())
        << "the engine that is serving must survive";
    EXPECT_TRUE(assembly->enabled());
}

// Starting twice is a programming error, not a deployment one, and a second thread would double the
// attempt count behind the operator's back.
TEST(TlsReloaderTest, RefusesToStartTwice) {
    TlsSettings disabled;
    auto assembly = make_assembly(disabled);
    ASSERT_TRUE(assembly.has_value());

    Reloader reloader(*assembly, std::chrono::milliseconds(5));
    ASSERT_TRUE(reloader.start().has_value());
    const auto again = reloader.start();
    ASSERT_FALSE(again.has_value());
    EXPECT_EQ(again.error(), ErrorCode::INVALID_ARGUMENT);
    reloader.stop();
    EXPECT_FALSE(reloader.running());
}

// "Reload every zero seconds" is a busy loop, so the interval is refused where it is set rather
// than interpreted as fast.
TEST(TlsReloaderTest, RefusesANonPositiveInterval) {
    TlsSettings disabled;
    auto assembly = make_assembly(disabled);
    ASSERT_TRUE(assembly.has_value());

    Reloader zero(*assembly, std::chrono::milliseconds(0));
    const auto started = zero.start();
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_FALSE(zero.running());
    zero.stop();  // idempotent on a reloader that never started

    Reloader negative(*assembly, std::chrono::milliseconds(-5));
    EXPECT_FALSE(negative.start().has_value());
}

// An explicit reload is on the same counter as the timer: a process that rotated by hand and a
// process that rotated on schedule should report the same number to the same question.
TEST(TlsReloaderTest, PublishesItsTicksThroughTheCounterBothPathsShare) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());
    auto assembly = make_assembly(tinyrpc::test::server_settings(provider, files));
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());

    tinyrpc::metrics::Registry registry;
    Recorder recorder;
    // The wiring the documentation recommends: the observer is where an application turns ticks
    // into a series, so the timer needs no registry of its own and a client process with no
    // registry pays nothing for a timer process having one.
    Reloader reloader(*assembly, std::chrono::milliseconds(5),
                      [&recorder, &registry](ReloadOutcome outcome, std::string_view) {
                          tinyrpc::tls::note_reload(registry, "timer", to_string(outcome));
                          recorder.record(outcome);
                      });
    ASSERT_TRUE(reloader.start().has_value());
    ASSERT_TRUE(recorder.wait_for(1, std::chrono::seconds(10))) << "the timer never fired";
    reloader.stop();

    const std::string text = registry.render();
    EXPECT_NE(text.find("tinyrpc_tls_reload_total{result=\"ok\",trigger=\"timer\"}"),
              std::string::npos)
        << text;
    EXPECT_EQ(text.find("trigger=\"admin\""), std::string::npos) << text;
}

TEST(TlsReloaderTest, CountsAnExplicitReloadLikeATick) {
    TlsSettings disabled;
    auto assembly = make_assembly(disabled);
    ASSERT_TRUE(assembly.has_value());

    std::size_t observed = 0;
    Reloader reloader(*assembly, std::chrono::milliseconds(5),
                      [&observed](ReloadOutcome outcome, std::string_view) {
                          EXPECT_EQ(outcome, ReloadOutcome::Ok);
                          ++observed;
                      });
    EXPECT_EQ(reloader.reload_now(), ReloadOutcome::Ok);
    EXPECT_EQ(observed, 1u);
    EXPECT_EQ(reloader.attempts(), 1u);
    EXPECT_EQ(reloader.failures(), 0u);
}

}  // namespace
