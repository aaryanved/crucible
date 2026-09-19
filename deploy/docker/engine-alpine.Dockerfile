# Engine build and runtime on Alpine (musl libc, a different libm).
FROM alpine:3.20 AS build
RUN apk add --no-cache build-base cmake samurai zstd-dev flatbuffers-dev flatc git linux-headers
WORKDIR /src
COPY CMakeLists.txt ./
COPY engine engine
COPY planners planners
COPY pipelines/synthetic pipelines/synthetic
ARG RUN_TESTS=1
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCRUCIBLE_WITH_ONNX=OFF \
    && cmake --build build \
    && if [ "$RUN_TESTS" = 1 ]; then ctest --test-dir build --output-on-failure -E Pdm200; fi

FROM alpine:3.20
RUN apk add --no-cache zstd-libs libstdc++
COPY --from=build /src/build/bin/crucible-sim /src/build/bin/crucible-planner-host /usr/local/bin/
ENTRYPOINT ["crucible-sim"]
