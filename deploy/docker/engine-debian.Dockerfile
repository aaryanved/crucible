# Engine build and runtime on Debian (glibc).
FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake ninja-build libzstd-dev flatbuffers-compiler libflatbuffers-dev ca-certificates git \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY engine engine
COPY planners planners
COPY pipelines/synthetic pipelines/synthetic
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCRUCIBLE_WITH_ONNX=OFF \
    && cmake --build build \
    && ctest --test-dir build --output-on-failure -E Pdm200

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends libzstd1 && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/build/bin/crucible-sim /src/build/bin/crucible-planner-host /usr/local/bin/
ENTRYPOINT ["crucible-sim"]
