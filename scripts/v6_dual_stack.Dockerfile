# The runner that hosts the dual-stack leg is a container image, not the Ubuntu 24.04 host
# itself, so the binaries built there still need the shared libraries they were linked
# against. The base is pinned to the same Ubuntu release as `runs-on: ubuntu-24.04`: glibc
# is the one dependency a mount cannot borrow, and a 22.04 image would refuse the binary with
# "GLIBC_2.38 not found" instead of running the test.
#
# The four libraries are what the shipped examples link when compression and TLS are on:
# zlib, lz4 and zstd for the codecs, libssl3 for the OpenSSL provider. mbedTLS is built from
# the fetched sources into the tree and needs nothing here. ca-certificates is granted so a
# future leg that dials a name rather than an address does not have to change this file.
FROM ubuntu:24.04

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        ca-certificates \
        libssl3 \
        zlib1g \
        liblz4-1 \
        libzstd1 \
    && rm -rf /var/lib/apt/lists/*

# No ENTRYPOINT and no CMD on purpose: every use of this image is one explicit command, and a
# default would turn a mistyped path into "the image started and did nothing", which is the
# kind of green a gate must not be able to earn.
