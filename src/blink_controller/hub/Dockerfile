# blink-hub: the hub service and the built web app, with FFmpeg and ffprobe as separate programs
# (technical approach 5.1 and 6).
#
#   docker compose build && docker compose up -d        (see README.md, "Deploy with Compose")
#
# The build context is src/blink_controller/ (compose.yaml: context ".."), because the web app and
# the contract it is type-checked against live next to the hub. Hub/Dockerfile.dockerignore keeps
# everything else (firmware, spikes, node_modules, virtual environments) out of the context.
#
# Every version is exact (NFR-MNT-01): the base images by tag, the Python packages by uv.lock, the
# web app's packages by package-lock.json. FFmpeg comes from the Debian release of the base image.

ARG PYTHON_IMAGE=python:3.12.14-slim-trixie
ARG UV_IMAGE=ghcr.io/astral-sh/uv:0.12.5
ARG NODE_IMAGE=node:24.19.0-alpine

FROM ${UV_IMAGE} AS uv

# ---- web app: the static files the hub serves (BLINK_HUB_WEB_DIST) ---------------------------------
FROM ${NODE_IMAGE} AS webapp
WORKDIR /w
COPY contract ./contract
COPY webapp/package.json webapp/package-lock.json ./webapp/
RUN cd webapp && npm ci --no-audit --no-fund
COPY webapp ./webapp
# "build" checks the generated API types against ../contract, type-checks, then bundles.
RUN cd webapp && npm run build

# ---- model: the object detector's weights, fetched once and checked byte for byte ------------------
# models.py holds the URL, size and SHA-256; a different file fails the build. Nothing downloads at run time.
FROM ${PYTHON_IMAGE} AS model
COPY hub/blink_hub/models.py /models.py
RUN python /models.py --fetch /models

# ---- build: a virtual environment holding the hub and its locked dependencies ----------------------
FROM ${PYTHON_IMAGE} AS build
COPY --from=uv /uv /usr/local/bin/uv
ENV UV_COMPILE_BYTECODE=1 \
    UV_LINK_MODE=copy \
    UV_PYTHON_DOWNLOADS=never \
    UV_PYTHON=/usr/local/bin/python3.12 \
    UV_PROJECT_ENVIRONMENT=/app/.venv
WORKDIR /src
# Dependencies first, so a change to the hub's own code does not reinstall them.
COPY hub/pyproject.toml hub/uv.lock hub/README.md ./
RUN uv sync --frozen --no-dev --no-install-project
COPY hub/blink_hub ./blink_hub
COPY hub/blink_push ./blink_push
RUN uv sync --frozen --no-dev --no-editable

# ---- run -----------------------------------------------------------------------------------------------
FROM ${PYTHON_IMAGE}
RUN apt-get update \
 && apt-get install -y --no-install-recommends ffmpeg tini tzdata \
 && rm -rf /var/lib/apt/lists/*
COPY --from=build /app/.venv /app/.venv
COPY --from=webapp /w/webapp/dist /app/web
COPY --from=model /models /app/models
ENV PATH=/app/.venv/bin:$PATH \
    PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    BLINK_HUB_SHARE_DIR=/share \
    BLINK_HUB_DATA_DIR=/data \
    BLINK_HUB_DEVICE_PORT=8780 \
    BLINK_HUB_WEB_PORT=8781 \
    BLINK_HUB_WEB_DIST=/app/web \
    BLINK_HUB_REQUIRE_MOUNTS=true \
    BLINK_HUB_MODELS_DIR=/app/models
# Proves that OpenCV and the model load and run in this image; the build fails otherwise.
RUN python -m blink_hub.detect_worker --selftest
# The image writes nothing outside /share and /data, so it runs as any user; compose.yaml picks the
# owner of the share's files so that what the hub writes can be opened and deleted over the network.
USER 1000:1000
EXPOSE 8780 8781
HEALTHCHECK --interval=30s --timeout=5s --start-period=30s --retries=3 \
    CMD ["python", "-c", "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8780/healthz', timeout=4)"]
# tini forwards SIGTERM to the hub (which finishes a filing in progress) and reaps ffmpeg children.
ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["blink-hub"]
