# Auto-collecting C++20 Makefile
#
# - every .cpp in src/   is compiled once into a shared object file
# - every .cpp in main/  is built as its own standalone program entry point
# - incremental builds via -MMD/-MP (header dependency files are auto-included)
#
# Layout:
#   src/     library sources (compiled into build/*.o)
#   main/    entry points (one program per .cpp)
#   build/   object + dependency files
#   bin/     built programs

CXX      ?= g++
CXXFLAGS ?= -std=c++20 -Wall -Wextra -O2 -g -MMD -MP
LDFLAGS  ?=
LDLIBS   ?=

SRC_DIR   := src
MAIN_DIR  := main
BUILD_DIR := .build
BIN_DIR   := bin

# --- auto-collect sources ---------------------------------------------------

SRC_DIRS := $(shell find $(SRC_DIR) -type d -not -path '*/.*')
INCS := $(foreach inc, $(SRC_DIRS), -I$(inc))
SRCS := $(foreach inc, $(SRC_DIRS), $(wildcard $(inc)/*.cpp))
OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))

MAINS := $(wildcard $(MAIN_DIR)/*.cpp)
MAIN_OBJS := $(patsubst $(MAIN_DIR)/%.cpp,$(BUILD_DIR)/main/%.o,$(MAINS))
PROGS := $(patsubst $(MAIN_DIR)/%.cpp,$(BIN_DIR)/%,$(MAINS))

DEPS := $(OBJS:.o=.d) $(MAIN_OBJS:.o=.d)

# --- targets ----------------------------------------------------------------

.PHONY: all clean help compile-commands

all: $(PROGS)

# compile a shared object from src/
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCS) -c $< -o $@

# compile an entry-point object from main/ (kept separate so a main/ file
# with the same basename as a src/ file doesn't collide)
$(BUILD_DIR)/main/%.o: $(MAIN_DIR)/%.cpp | $(BUILD_DIR)/main
	$(CXX) $(CXXFLAGS) $(INCS) -c $< -o $@

# link each program: its entry object + every object from src/
$(BIN_DIR)/%: $(BUILD_DIR)/main/%.o $(OBJS) | $(BIN_DIR)
	$(CXX) $(LDFLAGS) $< $(OBJS) -o $@ $(LDLIBS)

# order-only prerequisites: create output directories only when needed
$(BUILD_DIR):
	@mkdir -p $@

$(BUILD_DIR)/main:
	@mkdir -p $@

$(BIN_DIR):
	@mkdir -p $@

# pull in auto-generated dependency files for incremental rebuilds
-include $(DEPS)

# JSON compilation database for clangd / clang-tools.
# Run: make compile_commands.json   (or: make compile-commands)
COMPILE_COMMANDS := compile_commands.json

compile-commands: $(COMPILE_COMMANDS)

$(COMPILE_COMMANDS): Makefile | $(BUILD_DIR) $(BIN_DIR)
	@printf '[\n' > $@
	@sep=""; \
	for f in $(SRCS) $(MAINS); do \
	  case "$$f" in \
	    src/*) rel="$${f#src/}"; obj="$(BUILD_DIR)/$${rel%.cpp}.o" ;; \
	    main/*) rel="$${f#main/}"; obj="$(BUILD_DIR)/main/$${rel%.cpp}.o" ;; \
	    *) obj="$(BUILD_DIR)/$${f%.cpp}.o" ;; \
	  esac; \
	  abs="$$(cd "$$(dirname "$$f")" && pwd)/$$(basename "$$f")"; \
	  cmd="$(CXX) $(CXXFLAGS) $(INCS) -c $$f -o $$obj"; \
	  esc_cmd="$$(printf '%s' "$$cmd" | sed 's/\\/\\\\/g; s/"/\\"/g')"; \
	  esc_abs="$$(printf '%s' "$$abs" | sed 's/\\/\\\\/g; s/"/\\"/g')"; \
	  printf '%s  {\n    "directory": "%s",\n    "command": "%s",\n    "file": "%s"\n  }' "$$sep" "$$(pwd)" "$$esc_cmd" "$$esc_abs" >> $@; \
	  sep=",\n"; \
	done; \
	printf '\n]\n' >> $@

clean:
	rm -rf $(BUILD_DIR) $(BIN_DIR) $(COMPILE_COMMANDS)

help:
	@echo "Usage: make [target]"
	@echo ""
	@echo "Targets:"
	@echo "  all           build every program in main/ (default)"
	@echo "  clean         remove build/, bin/ and compile_commands.json"
	@echo "  compile-commands  generate compile_commands.json for clangd"
	@echo "  help          show this help"
	@echo ""
	@echo "Programs: $(if $(PROGS),$(PROGS),<none found in $(MAIN_DIR)/>)"
