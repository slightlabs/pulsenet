# Settings shared by GCC and Clang (and MinGW-w64 GCC on Windows).
# Included from mk/gcc.mk and mk/clang.mk, which set GNU_CXX first.

ifeq ($(origin CXX),default)
  CXX := $(GNU_CXX)
endif
ifeq ($(origin AR),default)
  AR := ar
endif

O := o
HAS_DEPFILES := 1
DEPFLAGS = -MMD -MP

STD_FLAG := -std=$(CXXSTD)

WARN_FLAGS := -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor
ifeq ($(WERROR),1)
  WARN_FLAGS += -Werror
endif

ifeq ($(BUILD),release)
  OPT_FLAGS := -O2 -DNDEBUG
  OPT_LDFLAGS :=
else ifeq ($(BUILD),debug)
  OPT_FLAGS := -O0 -g
  OPT_LDFLAGS :=
else ifeq ($(BUILD),asan)
  OPT_FLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined
  OPT_LDFLAGS := -fsanitize=address,undefined
else ifeq ($(BUILD),tsan)
  OPT_FLAGS := -O1 -g -fsanitize=thread
  OPT_LDFLAGS := -fsanitize=thread
else ifeq ($(BUILD),perf)
  # Fully optimised for benchmarks: -O3 and link-time optimisation, tuned for
  # this CPU unless NATIVE=0 (the binaries then may not run on other CPUs).
  OPT_FLAGS := -O3 -DNDEBUG -flto -fno-plt
  OPT_LDFLAGS := -O3 -flto
  ifneq ($(NATIVE),0)
    OPT_FLAGS += -march=native
  endif
else ifeq ($(BUILD),coverage)
  OPT_FLAGS := -O0 -g --coverage -fno-inline -fprofile-update=atomic
  OPT_LDFLAGS := --coverage
else
  $(error Unknown BUILD '$(BUILD)': use release, debug, asan, tsan, perf or coverage)
endif

ifeq ($(LTO),1)
  OPT_FLAGS += -flto
  OPT_LDFLAGS += -flto
endif

# Exported symbols are only those marked PULSE_API.
VIS_FLAGS := -fvisibility=hidden -fvisibility-inlines-hidden

ifeq ($(PLATFORM),windows)
  PIC_FLAG :=
  THREAD_FLAGS :=
  SYS_LIBS := -lws2_32 -lntdll -liphlpapi
else
  PIC_FLAG := -fPIC
  ifeq ($(PLATFORM),macos)
    THREAD_FLAGS :=
  else
    THREAD_FLAGS := -pthread
  endif
  SYS_LIBS :=
endif
OPT_FLAGS += $(THREAD_FLAGS)
OPT_LDFLAGS += $(THREAD_FLAGS)

# Library file names.
STATIC_NAME := libpulsenet.a
ifeq ($(PLATFORM),macos)
  SHARED_NAME := libpulsenet.$(VERSION_MAJOR).dylib
  SHARED_SYMLINKS := libpulsenet.dylib
  SHARED_LDFLAGS := -dynamiclib -install_name @rpath/$(SHARED_NAME) -current_version $(VERSION)
else ifeq ($(PLATFORM),windows)
  SHARED_NAME := pulsenet.dll
  SHARED_SYMLINKS :=
  IMPORT_NAME := libpulsenet.dll.a
  SHARED_LDFLAGS = -shared -Wl,--out-implib,$(LIBDIR)/$(IMPORT_NAME)
else
  SHARED_NAME := libpulsenet.so.$(VERSION)
  SHARED_SYMLINKS := libpulsenet.so.$(VERSION_MAJOR) libpulsenet.so
  SHARED_LDFLAGS := -shared -Wl,-soname,libpulsenet.so.$(VERSION_MAJOR)
endif

# $(call sysinclude,<dir>): include whose warnings are not reported
sysinclude = -isystem $(1)
# $(call compile,<flags>,<source>,<object>)
compile = $(CXX) $(DEPFLAGS) $(1) -c $(2) -o $(3)
# $(call archive,<library>,<objects>)
archive = $(AR) rcs $(1) $(2)
# $(call link_shared,<library>,<objects>)
link_shared = $(CXX) $(SHARED_LDFLAGS) $(OPT_LDFLAGS) -o $(1) $(2) $(LDFLAGS) $(SYS_LIBS)
# $(call link_exe,<program>,<objects and libraries>)
link_exe = $(CXX) $(OPT_LDFLAGS) -o $(1) $(2) $(LDFLAGS) $(LIBS) $(SYS_LIBS)
