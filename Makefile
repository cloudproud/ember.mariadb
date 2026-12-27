# Build one plugin per server ABI, plus a shared sender and installer.
.DEFAULT_GOAL := build
RUNTIME_ASSETS := ember-headers.tar.gz libember_native-linux-amd64.so ember-proto.tar.gz ember-conformance-linux-amd64.tar.gz
include runtime.mk

MARIADB_IMAGE ?= mariadb:11.4
MARIADB_IMAGES ?= mariadb:10.11 mariadb:11.4
TEST_TAG := ember-mariadb-test:$(subst :,-,$(subst /,-,$(MARIADB_IMAGE)))
DOCKER_BUILD := docker build --platform linux/amd64 --build-context runtime="$(RUNTIME_DIR)" -q \
	--build-arg EXTRA_CFLAGS="-Wall -Wextra -Werror"
SENSOR_RUN := docker run --rm --platform linux/amd64 -v "$(CURDIR)/tests":/usr/src/ember/tests:ro \
	-v "$(RUNTIME_DIR)":/runtime:ro -e PYTHONPATH=/runtime/tests:/runtime/proto
SMOKE_NETWORK ?= host

.PHONY: build package lint test-image test test-all smoke

# Don't mix a previous build's server versions with this bundle's runtime.
build: runtime
	rm -rf data/mariadb
	for image in $(MARIADB_IMAGES); do \
	  $(DOCKER_BUILD) --target so --output type=local,dest=data/mariadb --build-arg MARIADB_IMAGE="$$image" . || exit 1; \
	done
	cp install.sh data/mariadb/install.sh

package: build
	mkdir -p data/dist
	tar -czf data/dist/ember-mariadb-linux-amd64.tar.gz -C data/mariadb .

lint: runtime
	sh -n install.sh
	sh -n plugin/build.sh
	sh -n tests/run.sh
	$(DOCKER_BUILD) --target build --build-arg MARIADB_IMAGE="$(MARIADB_IMAGE)" . >/dev/null

test-image: runtime
	$(DOCKER_BUILD) --target test -t "$(TEST_TAG)" --build-arg MARIADB_IMAGE="$(MARIADB_IMAGE)" . >/dev/null

test: test-image
	$(SENSOR_RUN) -e EMBER_DUMP "$(TEST_TAG)" sh /usr/src/ember/tests/run.sh

test-all:
	for image in $(MARIADB_IMAGES); do $(MAKE) test MARIADB_IMAGE="$$image" || exit 1; done

# Only the standalone sender contacts the platform; the transient server uses a Unix socket.
smoke: test-image
	test -f "$(EMBER_KEY_FILE)" && test -n "$(EMBER_NODE)" || { echo "set EMBER_KEY_FILE and EMBER_NODE"; exit 1; }
	$(SENSOR_RUN) --network "$(SMOKE_NETWORK)" -v "$(abspath $(EMBER_KEY_FILE))":/connection.key:ro \
	  -e EMBER_NODE -e EMBER_ADDRESSES -e EMBER_API_URL -e EMBER_ALLOW_INSECURE_HTTP "$(TEST_TAG)" \
	  python3 /usr/src/ember/tests/runner.py --smoke
