FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates cmake g++ make libssl-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B /out -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF -DAPEXNET_BUILD_SHARED=OFF -DAPEXNET_BUILD_SAMPLES=OFF \
    && cmake --build /out --target apexnet --parallel 2

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    libssl3 libstdc++6 && rm -rf /var/lib/apt/lists/*
COPY --from=build /out/apexnet /usr/local/bin/apexnet
USER 65532:65532
EXPOSE 45000/udp
ENTRYPOINT ["/usr/local/bin/apexnet"]
CMD ["dedicated", "45000", "0.0.0.0", "20", "32"]
