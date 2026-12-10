# Packages and signs the staged musl build. The image holds only Alpine packages
# and repository scripts, so no code built from third-party source runs next to
# the signing key. Same pinned base as dependencies/Dockerfile.
FROM alpine:3.21@sha256:ce64758a109eb420d874a118f87920e625e12d3634e03b4a5573fd9f6e5d3507
RUN apk add --no-cache abuild=3.14.1-r4 bash python3
COPY builder/musl/sign builder/musl/check-staged-tree.py builder/musl/export-artifacts /src/builder/musl/
COPY builder/portable/host_libraries.py builder/portable/host-libraries.json /src/builder/portable/
COPY alpine/kasmvncserver/kasmvncserver.post-install alpine/kasmvncserver/kasmvncserver.post-deinstall /src/alpine/kasmvncserver/
ENTRYPOINT ["/src/builder/musl/sign"]
