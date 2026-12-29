FROM gcc:16 AS toolchain

RUN apt-get update \
    && apt-get install -y --no-install-recommends cmake ninja-build python3 valgrind \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /workspace

FROM toolchain AS gruagach-linux

COPY . /workspace
RUN chmod +x /workspace/scripts/*.sh \
    && /workspace/scripts/build-and-test.sh --build-only --mode both --build-dir /opt/gruagach/build

CMD ["/workspace/scripts/build-and-test.sh", "--test-only", "--mode", "both", "--build-dir", "/opt/gruagach/build"]
