# etcli — thin wrapper around the CMake presets.
#
# The presets are the contract (CMakePresets.json); this file exists so the
# common loops are one word instead of three flags, and so the lint gate has
# a single name that CI and a human invoke identically.

CLANG_BIN_DIR   ?= /opt/homebrew/opt/llvm/bin
CLANG_FORMAT    ?= $(CLANG_BIN_DIR)/clang-format
CLANG_TIDY      ?= $(CLANG_BIN_DIR)/clang-tidy
BUILD_DIR       ?= build/debug

# tests/compile_fail/ is excluded on purpose: those fixtures are supposed to be
# ill-formed, so clang-format would reformat code nobody reads and clang-tidy
# would report every deliberate static_assert as a finding.
CPP_FILES := $(shell find src tests examples -type f \( -name '*.cppm' -o -name '*.cpp' \) -not -path 'tests/compile_fail/*' 2>/dev/null)

# tests/consumer/ is its own CMake project, built against an installed package,
# so the compilation database has no entry for it: clang-tidy would borrow the
# flags of another file, and that file's module map need not name every module
# the consumer imports. It is formatted here and compiled by `consumer_check`.
TIDY_FILES := $(filter-out tests/consumer/%,$(CPP_FILES))

.DEFAULT_GOAL := help

.PHONY: help
help: ## Show this help
	@grep -E '^[a-zA-Z_-]+:.*?## .*$$' $(MAKEFILE_LIST) \
		| awk 'BEGIN {FS = ":.*?## "}; {printf "  \033[36m%-16s\033[0m %s\n", $$1, $$2}'

.PHONY: toolchain-check
toolchain-check: ## Verify the pinned toolchain; report whether reflection is available
	scripts/toolchain-probe.sh

.PHONY: configure
configure: ## Configure the debug preset
	cmake --preset debug

.PHONY: build
build: ## Build the debug preset
	cmake --build --preset debug

.PHONY: test
test: ## Build and run the debug test suite
	cmake --build --preset debug
	ctest --preset debug

.PHONY: asan
asan: ## Build and run the suite under ASan + UBSan
	cmake --preset asan
	cmake --build --preset asan
	ctest --preset asan

.PHONY: release
release: ## Build and run the suite optimized
	cmake --preset release
	cmake --build --preset release
	ctest --preset release

.PHONY: lint
lint: ## Pinned clang-format + clang-tidy + doxygen gate
	@echo "== lint: clang-format --dry-run --Werror (pinned $(CLANG_FORMAT)) =="
	$(CLANG_FORMAT) --dry-run --Werror $(CPP_FILES)
	@echo "== lint: clang-tidy (pinned $(CLANG_TIDY)) =="
	@# clang-tidy needs a compilation database with materialized module BMIs,
	@# so the debug tree must be BUILT, not merely configured, before this
	@# target can say anything true.
	@test -f $(BUILD_DIR)/compile_commands.json || { \
		echo "error: $(BUILD_DIR)/compile_commands.json missing — run 'make build' first"; exit 1; }
	$(CLANG_TIDY) -p $(BUILD_DIR) $(TIDY_FILES)
	@echo "== lint: doxygen Doxyfile.lint (retries only on signal death; see docs/toolchain-parity.md) =="
	scripts/cpp-lint-doxygen.sh Doxyfile.lint

.PHONY: format
format: ## Rewrite sources in place with the pinned clang-format
	$(CLANG_FORMAT) -i $(CPP_FILES)

.PHONY: clean
clean: ## Remove all build trees and lint output
	rm -rf build doxygen-lint-output compile_commands.json
