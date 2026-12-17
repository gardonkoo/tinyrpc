#!/usr/bin/env bash
# Run the focused fault-injection gate against an already built release tree.
#
# The cases cover peer disconnect, slow readers, malformed frames, timeouts,
# drain and reconnect behavior. They are ordinary gtest cases so a developer can
# reproduce any failure with the filter printed below.
set -euo pipefail

build_dir="${1:-build/gcc/release}"
binary="${build_dir}/tests/tinyrpc_tests"
filter='FaultInjectionTest.*:GracefulShutdownTest.*:HttpClientTimeoutTest.*:HttpIdleTimeoutTest.*:KeepAliveTest.*:RpcChannelMultiplexTest.ReconnectsAfterOneCallTearsDownTheConnectionOfAnother:ConnectionTest.ClosesOnMalformedFrame*:HttpServerProtocolTest.RejectsMalformedRequestsWith400'

if [ ! -x "${binary}" ]; then
    echo "fault-injection: missing test binary ${binary}" >&2
    echo "build it first with scripts/build.sh release" >&2
    exit 2
fi

echo "fault-injection filter: ${filter}"
"${binary}" --gtest_color=no --gtest_filter="${filter}"