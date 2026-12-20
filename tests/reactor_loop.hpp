#ifndef TINYRPC_TESTS_REACTOR_LOOP_HPP
#define TINYRPC_TESTS_REACTOR_LOOP_HPP

#include <functional>
#include <thread>
#include <utility>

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
    // `first` runs on the loop's own thread before it parks in the reactor, for the state that
    // has to be published from that thread -- the id a case compares a handler's thread against.
    explicit ReactorLoop(DefaultReactor& reactor, std::function<void()> first = {})
        : reactor_(reactor), thread_([&reactor, first = std::move(first)] {
              if (first) {
                  first();
              }
              (void)reactor.run();
          }) {}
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