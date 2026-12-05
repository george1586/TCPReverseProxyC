FROM gcc:12-bookworm AS build
RUN apt-get update && apt-get install -y --no-install-recommends libssl-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY makefile *.cpp *.hpp ./
RUN make -j2 revproxy server1 server2 server3 && g++ --version > build-info.txt

FROM debian:bookworm-slim AS runtime
RUN apt-get update && apt-get install -y --no-install-recommends libstdc++6 libssl3 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --uid 10001 --create-home tcpproxy
WORKDIR /app
COPY --from=build /src/revproxy /src/server1 /src/server2 /src/server3 ./
COPY --from=build /src/build-info.txt ./
USER tcpproxy
CMD ["./revproxy"]

FROM runtime AS test
USER root
RUN apt-get update && apt-get install -y --no-install-recommends python3 openssl && rm -rf /var/lib/apt/lists/*
COPY tests ./tests
USER tcpproxy
CMD ["sh", "-c", "python3 tests/integration.py && python3 tests/extensions.py"]
