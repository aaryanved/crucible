# Worker: the Go worker loop, the engine, the in-image planner host, and the
# docker CLI for launching sandboxed third-party planner containers.
FROM debian:bookworm-slim AS engine
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake ninja-build libzstd-dev flatbuffers-compiler libflatbuffers-dev ca-certificates git \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY engine engine
COPY planners planners
COPY pipelines/synthetic pipelines/synthetic
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCRUCIBLE_WITH_ONNX=OFF -DCRUCIBLE_BUILD_TESTS=OFF \
    && cmake --build build --target crucible-sim crucible-planner-host

FROM golang:1.27-bookworm AS go
WORKDIR /src
COPY go.mod go.sum ./
RUN go mod download
COPY orchestrator orchestrator
COPY api api
RUN CGO_ENABLED=0 go build -o /out/crucible ./orchestrator/cmd/crucible

FROM docker:27-cli AS dockercli

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends libzstd1 ca-certificates && rm -rf /var/lib/apt/lists/*
COPY --from=engine /src/build/bin/crucible-sim /src/build/bin/crucible-planner-host /usr/local/bin/
COPY --from=go /out/crucible /usr/local/bin/
COPY --from=dockercli /usr/local/bin/docker /usr/local/bin/docker
COPY deploy/sandbox/seccomp-planner.json /etc/crucible/seccomp-planner.json
COPY deploy/sandbox/test_sandbox.sh /usr/local/bin/test-sandbox
ENV CRUCIBLE_SIM=/usr/local/bin/crucible-sim
WORKDIR /var/lib/crucible
ENTRYPOINT ["crucible"]
CMD ["worker"]
