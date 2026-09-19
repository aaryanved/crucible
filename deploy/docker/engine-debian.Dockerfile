# Engine build and runtime on Debian (glibc).
FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake ninja-build libzstd-dev flatbuffers-compiler libflatbuffers-dev ca-certificates git curl \
    && rm -rf /var/lib/apt/lists/*
# ONNX Runtime for the learned planner (official release build).
ARG ORT_VERSION=1.22.0
RUN arch=$(uname -m | sed 's/x86_64/x64/') \
    && curl -fsSL https://github.com/microsoft/onnxruntime/releases/download/v${ORT_VERSION}/onnxruntime-linux-${arch}-${ORT_VERSION}.tgz \
       | tar xz -C /opt && mv /opt/onnxruntime-linux-* /opt/onnxruntime
WORKDIR /src
COPY CMakeLists.txt ./
COPY engine engine
COPY planners planners
COPY pipelines/synthetic pipelines/synthetic
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCRUCIBLE_WITH_ONNX=ON \
    && cmake --build build \
    && ctest --test-dir build --output-on-failure -E Pdm200

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends libzstd1 && rm -rf /var/lib/apt/lists/*
COPY --from=build /opt/onnxruntime/lib/ /usr/local/lib/
RUN ldconfig
COPY --from=build /src/build/bin/crucible-sim /src/build/bin/crucible-planner-host /usr/local/bin/
COPY planners/learned/model /usr/local/share/crucible/model
ENV CRUCIBLE_LEARNED_MODEL=/usr/local/share/crucible/model/planner.onnx
ENTRYPOINT ["crucible-sim"]
