# Memory Allocator build
PROJECT_NAME := memory-allocator
BUILD_DIR := build
SRC_DIR := src
INCLUDE_DIR := include
TEST_DIR := tests

UNAME_S := $(shell uname -s)

CC ?= gcc
# CFLAGS and LDFLAGS are for the user (make CFLAGS="-O0 -g"). Required flags
# live in ALL_CFLAGS so that overriding CFLAGS does not drop them.
CFLAGS ?= -O2
LDFLAGS ?=
# _DEFAULT_SOURCE exposes sbrk, MAP_ANONYMOUS, and other POSIX/BSD names
# that strict -std=c11 hides on glibc. -fno-builtin stops the compiler from
# treating malloc, free, and memset as the C library's: it would otherwise
# assume things about our malloc (and could turn malloc + memset into a call
# to calloc, which calls malloc + memset, forever).
ALL_CFLAGS := -std=c11 -D_DEFAULT_SOURCE -fno-builtin -Wall -Wextra -Werror -I$(INCLUDE_DIR) \
	$(CFLAGS)
ALL_LDFLAGS := $(LDFLAGS)
LIBS := -lpthread

# DEBUG=1 builds without optimization and with full debug info.
ifeq ($(DEBUG),1)
ALL_CFLAGS += -g3 -O0 -DDEBUG -fno-omit-frame-pointer
endif

# SANITIZE=1 builds with UBSan. AddressSanitizer and ThreadSanitizer cannot be
# used here: they replace malloc and free, which is what this project does.
ifeq ($(SANITIZE),1)
ALL_CFLAGS += -g -fno-omit-frame-pointer -fsanitize=undefined -fno-sanitize-recover=all
ALL_LDFLAGS += -fsanitize=undefined
endif

SOURCES := $(wildcard $(SRC_DIR)/*.c)
HEADERS := $(wildcard $(INCLUDE_DIR)/*.h)
OBJECTS := $(SOURCES:$(SRC_DIR)/%.c=$(BUILD_DIR)/%.o)
TEST_SOURCES := $(wildcard $(TEST_DIR)/*.c)
TEST_BINS := $(TEST_SOURCES:$(TEST_DIR)/%.c=$(BUILD_DIR)/test_%)
FORMAT_FILES := $(SOURCES) $(HEADERS) $(TEST_SOURCES)

STATIC_LIB := $(BUILD_DIR)/lib$(PROJECT_NAME).a
ifeq ($(UNAME_S),Darwin)
SHARED_LIB := $(BUILD_DIR)/lib$(PROJECT_NAME).dylib
SHARED_FLAGS := -dynamiclib
else
SHARED_LIB := $(BUILD_DIR)/lib$(PROJECT_NAME).so
SHARED_FLAGS := -shared -Wl,-soname,lib$(PROJECT_NAME).so
endif

.PHONY: all build test test-one check docs-check format format-check lint sanitize valgrind coverage docker-check \
	clean help

all: build

build: $(STATIC_LIB) $(SHARED_LIB)

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c $(HEADERS)
	@mkdir -p $(@D)
	$(CC) $(ALL_CFLAGS) -fPIC -c $< -o $@

$(STATIC_LIB): $(OBJECTS)
	ar rcs $@ $^

$(SHARED_LIB): $(OBJECTS)
	$(CC) $(SHARED_FLAGS) $(ALL_LDFLAGS) -o $@ $^ $(LIBS)

# Each tests/<name>.c becomes build/test_<name>, linked against the static
# library so that its malloc and free replace the C library's.
$(BUILD_DIR)/test_%: $(TEST_DIR)/%.c $(STATIC_LIB) $(HEADERS)
	$(CC) $(ALL_CFLAGS) -o $@ $< $(STATIC_LIB) $(ALL_LDFLAGS) $(LIBS)

test: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t"; ./$$t; done

# Run one test program: make test-one T=allocator
test-one: $(BUILD_DIR)/test_$(T)
	./$(BUILD_DIR)/test_$(T)

check: format-check lint docs-check test

format:
	clang-format -i $(FORMAT_FILES)

format-check:
	clang-format --dry-run --Werror $(FORMAT_FILES)

lint:
	cppcheck --enable=warning,performance,portability --error-exitcode=1 --inline-suppr \
		--suppress=missingIncludeSystem -D_DEFAULT_SOURCE -I$(INCLUDE_DIR) $(SRC_DIR) $(TEST_DIR)

# Code quoted in docs/ must match the source (see the script for the rules).
docs-check:
	python3 scripts/check_doc_snippets.py

sanitize:
	$(MAKE) clean
	$(MAKE) SANITIZE=1 test

# By default valgrind replaces any malloc it finds, including ours. The
# soname-synonyms option keeps our allocator in place, so valgrind checks it
# for uninitialized reads and invalid accesses (not for leaks or heap misuse,
# which it can only see in its own malloc).
valgrind: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do \
		ALLOCATOR_TEST_NO_RLIMIT=1 valgrind --soname-synonyms=somalloc=nouserintercepts \
			--error-exitcode=1 --track-origins=yes -q ./$$t; \
	done

coverage:
	$(MAKE) clean
	$(MAKE) CFLAGS="-O0 -g --coverage" LDFLAGS="--coverage" test
	gcov -o $(BUILD_DIR) $(SOURCES)

clean:
	rm -rf $(BUILD_DIR) *.gcov

# Run `make check` and `make sanitize` inside the Dockerfile's environment
# (Linux, same tools as CI). SYS_PTRACE lets LeakSanitizer run in a container.
DOCKER_IMAGE := ifs-memory-allocator-dev
docker-check:
	docker build -t $(DOCKER_IMAGE) .
	docker run --rm --cap-add=SYS_PTRACE -u "$$(id -u):$$(id -g)" -v "$(CURDIR)":/work \
		$(DOCKER_IMAGE) sh -c 'make check && make sanitize'

help:
	@echo "build             Build static and shared libraries in build/"
	@echo "test              Build and run every tests/*.c program"
	@echo "test-one T=name   Run build/test_<name> only"
	@echo "check             format-check + lint + docs-check + test"
	@echo "docs-check        Code quoted in docs/ matches the source"
	@echo "sanitize          Run tests under UBSan"
	@echo "valgrind          Run tests under valgrind"
	@echo "docker-check      Run check and sanitize in the Dockerfile's image"
	@echo "coverage          Build with --coverage, run tests, write .gcov files"
	@echo "DEBUG=1           Build with -O0 -g3"
