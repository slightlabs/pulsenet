# Pulse build (BP-01 .. BP-07). Requires GNU Make 3.82 or later.
# Run from the repository root, or with `make -C <root>`.
#
#   make                      static and shared library
#   make test                 build and run the unit tests (needs doctest; see README.md)
#   make memcheck             the unit tests under Valgrind
#   make examples | bench
#   make micro                Google Benchmark microbenchmarks (BENCHMARK_DIR=...)
#   make install PREFIX=/usr/local DESTDIR=
#   make info                 print the resolved configuration
#   make format | format-check | tidy   clang-format and clang-tidy (NF-10)
#
# Variables: TOOLCHAIN=gcc|clang|msvc  CXX=...  CXXSTD=c++11|c++14|c++17|c++20
#            BUILD=release|debug|asan|tsan|perf|coverage  LTO=0|1  NATIVE=0|1  WERROR=0|1  FPIC=0|1
#            BACKEND=poll (POSIX: portable poll() fallback instead of epoll/kqueue)
#            BUILDDIR=...  PREFIX=...  DESTDIR=...
# CPPFLAGS, CXXFLAGS, LDFLAGS and LIBS from the environment are honoured,
# which is how Conan passes its toolchain and dependency flags.

.SUFFIXES:
.DEFAULT_GOAL := all

include mk/platform.mk

# ---- Version: include/pulsenet/version.h is the single source ------------------
VERSION_HEADER := include/pulsenet/version.h
VERSION       := $(shell sed -n 's/.*PULSE_VERSION_STRING "\(.*\)".*/\1/p' $(VERSION_HEADER))
VERSION_MAJOR := $(shell sed -n 's/.*PULSE_VERSION_MAJOR \([0-9][0-9]*\).*/\1/p' $(VERSION_HEADER))
ifeq ($(VERSION),)
  $(error Could not read the version from $(VERSION_HEADER))
endif

# ---- Configuration ---------------------------------------------------------
TOOLCHAIN ?= $(DEFAULT_TOOLCHAIN)
CXXSTD    ?= c++11
BUILD     ?= release
LTO       ?= 0
WERROR    ?= 1
PREFIX    ?= /usr/local
DESTDIR   ?=
ifeq ($(PLATFORM),windows)
  FPIC ?= 0
else
  FPIC ?= 1
endif

ifeq ($(filter c++11 c++14 c++17 c++20 gnu++11 gnu++14 gnu++17 gnu++20,$(CXXSTD)),)
  $(error Unknown CXXSTD '$(CXXSTD)': use c++11, c++14, c++17 or c++20)
endif
ifeq ($(wildcard mk/$(TOOLCHAIN).mk),)
  $(error Unknown TOOLCHAIN '$(TOOLCHAIN)': use gcc, clang or msvc)
endif

BUILDDIR ?= build/$(PLATFORM)-$(TOOLCHAIN)-$(CXXSTD)-$(BUILD)$(BACKEND_TAG)
LIBDIR   := $(BUILDDIR)/lib
BINDIR   := $(BUILDDIR)/bin
OBJDIR   := $(BUILDDIR)/obj

include mk/$(TOOLCHAIN).mk

# ---- Sources ---------------------------------------------------------------
LIB_SRCS     := $(wildcard src/*.cpp) $(wildcard src/backend/$(BACKEND)/*.cpp)
TEST_SRCS    := $(wildcard tests/*.cpp)
EXAMPLE_SRCS := $(wildcard examples/*.cpp)
BENCH_SRCS   := $(wildcard bench/*.cpp)
HEADERS      := $(wildcard include/pulsenet/*.h) $(wildcard src/detail/*.h)

STATIC_OBJS := $(LIB_SRCS:%.cpp=$(OBJDIR)/static/%.$(O))
SHARED_OBJS := $(LIB_SRCS:%.cpp=$(OBJDIR)/shared/%.$(O))
TEST_OBJS   := $(TEST_SRCS:%.cpp=$(OBJDIR)/app/%.$(O))
APP_OBJS    := $(TEST_OBJS) $(EXAMPLE_SRCS:%.cpp=$(OBJDIR)/app/%.$(O)) $(BENCH_SRCS:%.cpp=$(OBJDIR)/app/%.$(O)) \
               $(patsubst %.cpp,$(OBJDIR)/app/%.$(O),$(wildcard bench/micro/*.cpp))
ALL_OBJS    := $(STATIC_OBJS) $(SHARED_OBJS) $(APP_OBJS)

STATIC_LIB   := $(LIBDIR)/$(STATIC_NAME)
SHARED_LIB   := $(LIBDIR)/$(SHARED_NAME)
TEST_EXE     := $(BINDIR)/pulse_tests$(EXE)
EXAMPLE_EXES := $(EXAMPLE_SRCS:examples/%.cpp=$(BINDIR)/%$(EXE))
BENCH_EXES   := $(BENCH_SRCS:bench/%.cpp=$(BINDIR)/bench_%$(EXE))

# ---- Flags -----------------------------------------------------------------
ifeq ($(FPIC),1)
  STATIC_PIC := $(PIC_FLAG)
else
  STATIC_PIC :=
endif

BASE_CXXFLAGS   := $(STD_FLAG) $(WARN_FLAGS) $(OPT_FLAGS) -Iinclude -Isrc
STATIC_CXXFLAGS  = $(BASE_CXXFLAGS) $(VIS_FLAGS) $(STATIC_PIC) -DPULSE_STATIC $(CPPFLAGS) $(CXXFLAGS)
SHARED_CXXFLAGS  = $(BASE_CXXFLAGS) $(VIS_FLAGS) $(PIC_FLAG) -DPULSE_BUILDING_DLL $(CPPFLAGS) $(CXXFLAGS)
APP_CXXFLAGS     = $(BASE_CXXFLAGS) -DPULSE_STATIC $(CPPFLAGS) $(CXXFLAGS)

# Test framework headers, as a system include so its warnings never fail -Werror.
# Conan sets DOCTEST_INCLUDE; without Conan: make test DOCTEST_INCLUDE=/path/to/include
# USE_STD_HEADERS lets doctest print standard types (error_code, thread::id).
ifneq ($(DOCTEST_INCLUDE),)
$(TEST_OBJS): APP_CXXFLAGS += $(call sysinclude,$(DOCTEST_INCLUDE)) -DDOCTEST_CONFIG_USE_STD_HEADERS -DPULSE_TEST_BACKEND_$(BACKEND)
# Extra flags for the tests only, e.g. to silence a warning that doctest's
# macros raise on an old compiler.
$(TEST_OBJS): APP_CXXFLAGS += $(TEST_CXXFLAGS)
ifeq ($(TOOLCHAIN),clang)
# doctest includes <ciso646>, which libstdc++ 15 flags with #warning at C++20.
$(TEST_OBJS): APP_CXXFLAGS += -Wno-\#warnings
endif
endif

# ---- Targets ---------------------------------------------------------------
.PHONY: all static shared test memcheck examples bench bench-build coverage docs format format-check tidy install info clean distclean

all: static shared

static: $(STATIC_LIB)

shared: $(SHARED_LIB)

test: $(TEST_EXE)
	$(TEST_EXE) $(TEST_ARGS)

# The tests under Valgrind (NF-09): fails on any memory error or a definite
# leak. Use BUILD=debug for readable stacks.
VALGRIND ?= valgrind
VALGRIND_ARGS ?= --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,indirect \
                 --show-leak-kinds=definite,indirect --num-callers=30
memcheck: $(TEST_EXE)
	$(VALGRIND) $(VALGRIND_ARGS) $(TEST_EXE) $(TEST_ARGS)

$(TEST_OBJS): | check-doctest

.PHONY: check-doctest
check-doctest:
	@if [ -z "$(DOCTEST_INCLUDE)" ]; then \
	  echo "error: tests need doctest. Set DOCTEST_INCLUDE=/path/to/include, or use Conan (see README.md)."; \
	  exit 1; fi

examples: $(EXAMPLE_EXES)

# bench: build and run the loopback suite. bench-build: build only.
# For numbers, build with BUILD=perf (-O3, LTO, -march=native); see docs/perf.md.
bench: $(BENCH_EXES)
	@for b in $(BENCH_EXES); do echo "== $$b"; $$b $(BENCH_ARGS) || exit 1; done

bench-build: $(BENCH_EXES)

# micro: Google Benchmark microbenchmarks (bench/micro). Google Benchmark
# comes from Conan (bench/conanfile.txt); BENCHMARK_DIR is its package folder,
# holding include/ and lib/. MICRO_ARGS go to the program, e.g.
# MICRO_ARGS=--benchmark_filter=Buffer.
BENCHMARK_DIR ?=
MICRO_SRCS := $(wildcard bench/micro/*.cpp)
MICRO_OBJS := $(MICRO_SRCS:%.cpp=$(OBJDIR)/app/%.$(O))
MICRO_EXE  := $(BINDIR)/bench_micro$(EXE)
ifeq ($(TOOLCHAIN),msvc)
  BENCHMARK_LIBS := $(BENCHMARK_DIR)/lib/benchmark.lib shlwapi.lib
else
  BENCHMARK_LIBS := -L$(BENCHMARK_DIR)/lib -lbenchmark
endif
$(MICRO_OBJS): APP_CXXFLAGS += $(call sysinclude,$(BENCHMARK_DIR)/include) -DBENCHMARK_STATIC_DEFINE
$(MICRO_OBJS): | check-benchmark

micro: $(MICRO_EXE)
	$(MICRO_EXE) $(MICRO_ARGS)

micro-build: $(MICRO_EXE)

$(MICRO_EXE): $(MICRO_OBJS) $(STATIC_LIB)
	@mkdir -p $(@D)
	$(call link_exe,$@,$^ $(BENCHMARK_LIBS))

.PHONY: micro micro-build check-benchmark
check-benchmark:
	@if [ -z "$(BENCHMARK_DIR)" ]; then \
	  echo "error: micro needs Google Benchmark. Set BENCHMARK_DIR; see bench/conanfile.txt."; \
	  exit 1; fi

# Line and branch coverage of src/ and include/ (BUILD=coverage, needs gcovr).
COVERAGE_DIR ?= $(BUILDDIR)/coverage
coverage:
	@if [ "$(BUILD)" != coverage ]; then echo "error: run as: make coverage BUILD=coverage"; exit 1; fi
	if [ -d $(OBJDIR) ]; then find $(OBJDIR) -name '*.gcda' -delete; fi
	$(MAKE) test
	mkdir -p $(COVERAGE_DIR)
	gcovr -r . --filter 'src/' --filter 'include/' --exclude 'src/backend/kqueue/' --exclude 'src/backend/afd/' \
	  --exclude-unreachable-branches --exclude-throw-branches $(OBJDIR) \
	  --html-details $(COVERAGE_DIR)/index.html --txt-summary --xml $(COVERAGE_DIR)/coverage.xml $(GCOVR_ARGS)

# API reference (needs doxygen) into build/docs/api.
# ---- Style and static analysis (NF-10) ---------------------------------------
CLANG_FORMAT ?= clang-format
CLANG_TIDY   ?= clang-tidy
FORMAT_FILES := $(sort $(wildcard include/pulsenet/*.h src/*.cpp src/detail/*.h src/backend/*/*.cpp \
                  tests/*.cpp tests/*.h examples/*.cpp bench/*.cpp bench/micro/*.cpp))
format:
	$(CLANG_FORMAT) -i $(FORMAT_FILES)
format-check:
	$(CLANG_FORMAT) --dry-run -Werror $(FORMAT_FILES)
# Library sources for this platform's backend, checked with .clang-tidy.
tidy:
	$(CLANG_TIDY) -quiet $(LIB_SRCS) -- -std=$(CXXSTD) -Iinclude -Isrc -DPULSE_STATIC

docs:
	mkdir -p build/docs
	doxygen docs/Doxyfile

# ---- Libraries -------------------------------------------------------------
$(STATIC_LIB): $(STATIC_OBJS)
	@mkdir -p $(@D)
	@rm -f $@
	$(call archive,$@,$^)

$(SHARED_LIB): $(SHARED_OBJS)
	@mkdir -p $(@D)
	$(call link_shared,$@,$^)
	@$(foreach l,$(SHARED_SYMLINKS),ln -sf $(SHARED_NAME) $(LIBDIR)/$(l);) true

# ---- Programs (linked against the static library) --------------------------
$(TEST_EXE): $(TEST_OBJS) $(STATIC_LIB)
	@mkdir -p $(@D)
	$(call link_exe,$@,$^)

$(BINDIR)/%$(EXE): $(OBJDIR)/app/examples/%.$(O) $(STATIC_LIB)
	@mkdir -p $(@D)
	$(call link_exe,$@,$^)

$(BINDIR)/bench_%$(EXE): $(OBJDIR)/app/bench/%.$(O) $(STATIC_LIB)
	@mkdir -p $(@D)
	$(call link_exe,$@,$^)

# ---- Objects ---------------------------------------------------------------
$(OBJDIR)/static/%.$(O): %.cpp
	@mkdir -p $(@D)
	$(call compile,$(STATIC_CXXFLAGS),$<,$@)

$(OBJDIR)/shared/%.$(O): %.cpp
	@mkdir -p $(@D)
	$(call compile,$(SHARED_CXXFLAGS),$<,$@)

$(OBJDIR)/app/%.$(O): %.cpp
	@mkdir -p $(@D)
	$(call compile,$(APP_CXXFLAGS),$<,$@)

ifeq ($(HAS_DEPFILES),1)
-include $(ALL_OBJS:.$(O)=.d)
else
$(ALL_OBJS): $(HEADERS)
endif

# Keep objects of pattern-built programs.
.SECONDARY:

# ---- Install ---------------------------------------------------------------
ifeq ($(PLATFORM),linux)
  PC_LIBS_PRIVATE := -pthread
else ifeq ($(PLATFORM),freebsd)
  PC_LIBS_PRIVATE := -pthread
else ifeq ($(PLATFORM),windows)
  PC_LIBS_PRIVATE := -lws2_32 -lntdll -liphlpapi
else
  PC_LIBS_PRIVATE :=
endif

$(BUILDDIR)/pulsenet.pc: pulsenet.pc.in $(VERSION_HEADER)
	@mkdir -p $(@D)
	sed -e 's|@PREFIX@|$(PREFIX)|' -e 's|@VERSION@|$(VERSION)|' \
	    -e 's|@LIBS_PRIVATE@|$(PC_LIBS_PRIVATE)|' $< > $@

INSTALL_ROOT := $(DESTDIR)$(PREFIX)

install: all $(BUILDDIR)/pulsenet.pc
	mkdir -p $(INSTALL_ROOT)/include/pulsenet $(INSTALL_ROOT)/lib/pkgconfig
	cp include/pulsenet/*.h $(INSTALL_ROOT)/include/pulsenet/
	cp $(STATIC_LIB) $(INSTALL_ROOT)/lib/
ifeq ($(PLATFORM),windows)
	mkdir -p $(INSTALL_ROOT)/bin
	cp $(SHARED_LIB) $(INSTALL_ROOT)/bin/
	cp $(LIBDIR)/$(IMPORT_NAME) $(INSTALL_ROOT)/lib/
else
	cp $(SHARED_LIB) $(INSTALL_ROOT)/lib/
	@$(foreach l,$(SHARED_SYMLINKS),ln -sf $(SHARED_NAME) $(INSTALL_ROOT)/lib/$(l);) true
endif
	cp $(BUILDDIR)/pulsenet.pc $(INSTALL_ROOT)/lib/pkgconfig/

# ---- Housekeeping ----------------------------------------------------------
info:
	@echo "Pulse      $(VERSION)"
	@echo "PLATFORM   $(PLATFORM) (backend: $(BACKEND))"
	@echo "TOOLCHAIN  $(TOOLCHAIN) ($(CXX))"
	@echo "CXXSTD     $(CXXSTD)"
	@echo "BUILD      $(BUILD)  LTO=$(LTO)  WERROR=$(WERROR)  FPIC=$(FPIC)"
	@echo "BUILDDIR   $(BUILDDIR)"
	@echo "PREFIX     $(PREFIX)"

clean:
	rm -rf $(BUILDDIR)

distclean:
	rm -rf build
