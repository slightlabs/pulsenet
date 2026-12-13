#!/bin/bash
# The oldest compilers the spec names (NF-02): GCC 4.8.5 and Clang 3.4.2, on
# CentOS 7. Run in a centos:7 container with the repository at /src:
#   docker run --rm -v "$PWD:/src" centos:7 bash /src/ci/old-compilers.sh gcc|clang
set -e
toolchain=${1:?usage: old-compilers.sh gcc|clang}
bash /src/ci/centos7-setup.sh
cp -r /src /work && cd /work && rm -rf build
extra=
# doctest's SUBCASE macro declares a variable Clang 3.4 calls unused.
if [ "$toolchain" = clang ]; then extra="TEST_CXXFLAGS=-Wno-unused-variable"; fi
make -j"$(nproc)" test examples bench-build TOOLCHAIN="$toolchain" CXXSTD=c++11 \
  DOCTEST_INCLUDE=/work/third_party $extra
