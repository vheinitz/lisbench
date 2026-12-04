# Runtime image with the lisbench binary only (spec 9.11).
#   docker build -t lisbench .
#   docker run -p 8770:8770 -v lisbench-data:/var/lib/lisbench lisbench
# Further arguments replace the default command, e.g. a token file:
#   ... lisbench serve --http 0.0.0.0:8770 --captures /var/lib/lisbench --token-file /run/secrets/token
# The dependencies are fetched at configure time (cmake/deps.cmake), so the
# build needs network access.

FROM ubuntu:24.04 AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends cmake ninja-build g++ ca-certificates git \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DLISBENCH_BUILD_TESTS=OFF \
 && cmake --build /build --target lisbench \
 && strip /build/lisbench

FROM ubuntu:24.04
RUN useradd --system --home-dir /var/lib/lisbench --shell /usr/sbin/nologin lisbench \
 && mkdir -p /var/lib/lisbench && chown lisbench:lisbench /var/lib/lisbench
COPY --from=build /build/lisbench /usr/local/bin/lisbench
USER lisbench
VOLUME /var/lib/lisbench
EXPOSE 8770
ENTRYPOINT []
CMD ["lisbench", "serve", "--http", "0.0.0.0:8770", "--captures", "/var/lib/lisbench"]
