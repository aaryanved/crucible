# Sandboxed planner image: just the planner host and the built-in planners.
# A third-party planner image follows the same shape: link the SDK's
# planner_host.cpp against your planner and put `crucible-planner-host` on PATH.
FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake ninja-build libzstd-dev flatbuffers-compiler libflatbuffers-dev ca-certificates git \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY engine engine
COPY planners planners
COPY pipelines/synthetic pipelines/synthetic
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCRUCIBLE_WITH_ONNX=OFF -DCRUCIBLE_BUILD_TESTS=OFF \
    && cmake --build build --target crucible-planner-host

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends libzstd1 && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/build/bin/crucible-planner-host /usr/local/bin/
USER 65534:65534
ENTRYPOINT []
