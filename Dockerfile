# 回放服务镜像：纯 Debian bookworm，无外部依赖
FROM debian:bookworm-slim

WORKDIR /app
COPY . /app

RUN apt-get update \
 && apt-get install -y --no-install-recommends gcc libc6-dev make binutils \
 && rm -rf /var/lib/apt/lists/* \
 && make clean all \
 && apt-get purge -y --auto-remove gcc make binutils \
 && apt-get clean \
 && rm -rf /var/lib/apt/lists/*

ENV LIBDIR=/app/build HTML_PATH=/app/web/index.html PORT=8080
EXPOSE 8080
USER nobody
ENTRYPOINT ["/app/build/replayd"]
