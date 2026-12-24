# Builds ember.so against the server of MARIADB_IMAGE (an official mariadb image, or one based on it).
# `--target so --output DIR` writes mariadb-MAJOR.MINOR/ember.so and its VERSION; the `build` stage is that server with
# the compiler and its plugin headers; the `test` stage, which `make test` tests, is that with the plugin installed by
# install.sh, Python and the SQL client of tests/client.c.
ARG MARIADB_IMAGE=mariadb:11.4

FROM ${MARIADB_IMAGE} AS build
COPY plugin/build.sh /usr/src/ember/plugin/
RUN sh /usr/src/ember/plugin/build.sh deps
COPY plugin/ember.c /usr/src/ember/plugin/
COPY --from=runtime include/ember_db.h /usr/src/ember/plugin/
ARG EXTRA_CFLAGS=""
RUN EXTRA_CFLAGS="$EXTRA_CFLAGS" sh /usr/src/ember/plugin/build.sh so /out

FROM build AS bundle
COPY --from=runtime libember_native-linux-amd64.so /out/libember_native.so

FROM bundle AS test
RUN set -eux; apt-get update; apt-get install -y --no-install-recommends python3 python3-cryptography; rm -rf /var/lib/apt/lists/*
COPY tests/client.c /usr/src/ember/tests/
ARG EXTRA_CFLAGS=""
RUN cc -O2 -Wall -Wextra $EXTRA_CFLAGS -o /usr/local/bin/ember-sql /usr/src/ember/tests/client.c \
    $(mariadb_config --cflags --libs)
COPY install.sh /out/
RUN /out/install.sh

FROM scratch AS so
COPY --from=bundle /out/ /
