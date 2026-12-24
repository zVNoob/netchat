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
OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/src/%.o,$(SRCS))

MAINS := $(wildcard $(MAIN_DIR)/*.cpp)
MAIN_OBJS := $(patsubst $(MAIN_DIR)/%.cpp,$(BUILD_DIR)/main/%.o,$(MAINS))
PROGS := $(patsubst $(MAIN_DIR)/%.cpp,$(BIN_DIR)/%,$(MAINS))

DEPS := $(OBJS:.o=.d) $(MAIN_OBJS:.o=.d)

# Keep object files (don't let make delete them as "intermediate") so
# incremental rebuilds only recompile what changed.
.SECONDARY: $(OBJS) $(MAIN_OBJS)

# --- targets ----------------------------------------------------------------

.PHONY: all clean help compile-commands

all: $(PROGS)

# compile a shared object from src/ (output under .build/src/, so it never
# collides with .build/main/ entry-point objects — keeps the two pattern
# rules non-overlapping so incremental rebuilds work)
$(BUILD_DIR)/src/%.o: $(SRC_DIR)/%.cpp | $(BUILD_DIR)/src
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(INCS) -c $< -o $@

# compile an entry-point object from main/ (kept separate so a main/ file
# with the same basename as a src/ file doesn't collide)
$(BUILD_DIR)/main/%.o: $(MAIN_DIR)/%.cpp | $(BUILD_DIR)/main
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(INCS) -c $< -o $@

# link each program: its entry object + every object from src/
$(BIN_DIR)/%: $(BUILD_DIR)/main/%.o $(OBJS) | $(BIN_DIR)
	$(CXX) $(LDFLAGS) $< $(OBJS) -o $@ $(LDLIBS)

# order-only prerequisites: create output directories only when needed
$(BUILD_DIR)/src:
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
	@first=1; \
	for f in $(SRCS) $(MAINS); do \
	  case "$$f" in \
	    src/*) rel="$${f#src/}"; obj="$(BUILD_DIR)/src/$${rel%.cpp}.o" ;; \
	    main/*) rel="$${f#main/}"; obj="$(BUILD_DIR)/main/$${rel%.cpp}.o" ;; \
	    *) obj="$(BUILD_DIR)/$${f%.cpp}.o" ;; \
	  esac; \
	  abs="$$(cd "$$(dirname "$$f")" && pwd)/$$(basename "$$f")"; \
	  cmd="$(CXX) $(CXXFLAGS) $(INCS) -c $$f -o $$obj"; \
	  esc_cmd="$$(printf '%s' "$$cmd" | sed 's/\\/\\\\/g; s/"/\\"/g')"; \
	  esc_abs="$$(printf '%s' "$$abs" | sed 's/\\/\\\\/g; s/"/\\"/g')"; \
	  if [ $$first -eq 1 ]; then first=0; else printf ',\n' >> $@; fi; \
	  printf '  {\n    "directory": "%s",\n    "command": "%s",\n    "file": "%s"\n  }' "$$(pwd)" "$$esc_cmd" "$$esc_abs" >> $@; \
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
