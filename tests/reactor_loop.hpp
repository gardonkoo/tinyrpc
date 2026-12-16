#ifndef TINYRPC_TESTS_REACTOR_LOOP_HPP
#define TINYRPC_TESTS_REACTOR_LOOP_HPP

#include <thread>

#include "tinyrpc/net/default_reactor.hpp"

namespace tinyrpc::test {

// A reactor loop that stops and joins on scope exit.
//
// Tests that run a server on their own thread normally join in TearDown, but a case that
// fails between `start()` and the join leaves a joinable std::thread behind, and destroying
// one calls std::terminate -- so an assertion failure turns into a core dump that says
// nothing about what went wrong. An object whose destructor joins cannot be skipped.
class ReactorLoop {
public:
    explicit ReactorLoop(DefaultReactor& reactor)
        : reactor_(reactor), thread_([&reactor] { (void)reactor.run(); }) {}
    ~ReactorLoop() { stop(); }

    ReactorLoop(const ReactorLoop&) = delete;
    ReactorLoop& operator=(const ReactorLoop&) = delete;
    ReactorLoop(ReactorLoop&&) = delete;
    ReactorLoop& operator=(ReactorLoop&&) = delete;

    void stop() {
        if (!thread_.joinable()) {
            return;
        }
        reactor_.stop();
        thread_.join();
    }

private:
    DefaultReactor& reactor_;
    std::thread thread_;
};

}  // namespace tinyrpc::test

#endif  // TINYRPC_TESTS_REACTOR_LOOP_HPP