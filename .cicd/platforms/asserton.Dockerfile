# syntax=docker/dockerfile:1
FROM ubuntu:noble
ENV TZ="America/New_York"
ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y \
    lsb-release \
    wget \
    software-properties-common \
    gnupg

RUN add-apt-repository ppa:deadsnakes/ppa -y
RUN apt-get update

RUN apt-get update && apt-get upgrade -y && \
    apt-get install -y build-essential      \
                       openjdk-21-jre-headless \
                       cmake                \
                       git                  \
                       jq                   \
                       libcurl4-openssl-dev \
                       libgmp-dev           \
                       ninja-build          \
                       python3              \
                       python3-dev          \
                       python3-pip          \
                       python3-numpy        \
                       file                 \
                       zlib1g-dev           \
                       zstd                 \
                       ccache               \
                       curl                 \
                       zip                  \
                       unzip                \
                       tar                  \
                       vim                  \
                       sudo                 \
                       doxygen              \
                       golang               \
                       gcc-14               \
                       g++-14               \
                       libstdc++-14-dev     \
                       libboost-all-dev     \
                       libssl-dev           \
                       libusb-1.0-0-dev     \
                       pkg-config           \
                       libffi-dev           \
                       libedit-dev          \
                       libxml2-dev          \
                       libncurses-dev       \
                       libtinfo-dev         \
                       libzstd-dev          \
                       libbz2-dev           \
                       liblzma-dev          \
                       autoconf             \
                       automake             \
                       libtool              \
                       htop

RUN update-alternatives --install /usr/bin/gcc gcc /usr/bin/gcc-14 100 && \
    update-alternatives --install /usr/bin/g++ g++ /usr/bin/g++-14 100

RUN wget -nv -O /usr/share/keyrings/apt-llvm.asc https://apt.llvm.org/llvm-snapshot.gpg.key && \
    echo "deb [signed-by=/usr/share/keyrings/apt-llvm.asc] https://apt.llvm.org/noble/ llvm-toolchain-noble-23 main" > /etc/apt/sources.list.d/apt-llvm.list && \
    apt-get update && \
    apt-get install -y --no-install-recommends -t llvm-toolchain-noble-23 clang-23 clang-tools-23

ENV CC=/usr/bin/clang-23
ENV CXX=/usr/bin/clang++-23
ENV CMAKE_MAKE_PROGRAM=/usr/bin/ninja

COPY <<-EOF /extras.cmake
  # reset the build type to empty to disable any cmake default flags
  set(CMAKE_BUILD_TYPE "" CACHE STRING "" FORCE)
  set(CMAKE_C_FLAGS "-O3" CACHE STRING "")
  set(CMAKE_CXX_FLAGS "-O3" CACHE STRING "")
  # Workflow's command-line -DCMAKE_BUILD_TYPE=Release wins over the FORCE above,
  # bringing back -DNDEBUG via CMAKE_*_FLAGS_RELEASE.  Force the Release flags too
  # so asserts stay compiled regardless of which BUILD_TYPE wins.
  set(CMAKE_C_FLAGS_RELEASE   "-O3" CACHE STRING "" FORCE)
  set(CMAKE_CXX_FLAGS_RELEASE "-O3" CACHE STRING "" FORCE)
  set(SYSIO_ENABLE_RELEASE_BUILD_TEST "Off" CACHE BOOL "")
EOF

ENV SYSIO_PLATFORM_HAS_EXTRAS_CMAKE=1

# GitHub CLI from the official apt repository. The release workflows use `gh`
# inside these images (linux_amd64_build.yaml downloads the pinned wire-cdt
# release asset with `gh release download`), and it is installed in EVERY
# platform image rather than just the packaging one so the images stay uniform.
RUN mkdir -p -m 755 /etc/apt/keyrings \
    && wget -nv -O /etc/apt/keyrings/githubcli-archive-keyring.gpg https://cli.github.com/packages/githubcli-archive-keyring.gpg \
    && chmod go+r /etc/apt/keyrings/githubcli-archive-keyring.gpg \
    && echo "deb [arch=$(dpkg --print-architecture) signed-by=/etc/apt/keyrings/githubcli-archive-keyring.gpg] https://cli.github.com/packages stable main" \
       > /etc/apt/sources.list.d/github-cli.list \
    && apt-get update \
    && apt-get install -y gh
