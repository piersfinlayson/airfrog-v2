# Airfrog signing server. Build it in airfrog-v2/rust:
#
#   context=$(mktemp -d)
#   rsync -a --exclude target ./ "$context"
#   docker build -f "$context/airfrog-signing-server/Dockerfile" \
#       -t airfrog-signing-server "$context"

FROM rust:1-bookworm AS build

# Parallel build jobs increase memory use. Raise JOBS on a machine with more
# memory.
ARG JOBS=2

WORKDIR /src
COPY . .
RUN cargo build -p airfrog-signing-server --release --locked --jobs "${JOBS}"

FROM debian:bookworm-slim

RUN useradd --uid 10001 --home-dir /srv --no-create-home --shell /usr/sbin/nologin signer

COPY --from=build /src/target/release/airfrog-signing-server /usr/local/bin/

USER signer
WORKDIR /srv
ENTRYPOINT ["/usr/local/bin/airfrog-signing-server"]
