# MSVC (cl.exe / link.exe / lib.exe), driven by GNU Make from a Visual Studio
# developer prompt with MSYS2 sh on PATH (BP-06). cl accepts -I and -D, so
# the Makefile's include and define flags work unchanged.

ifeq ($(origin CXX),default)
  CXX := cl
endif
MSVC_LINK ?= link
MSVC_LIB ?= lib

O := obj
# cl cannot write make-style dependency files; objects depend on every header.
HAS_DEPFILES := 0

# MSVC has no C++11 mode: its oldest is C++14, the default. C++11
# conformance is enforced by the GCC and Clang builds in CI.
ifneq ($(filter c++11 gnu++11 c++14 gnu++14,$(CXXSTD)),)
  STD_FLAG := -std:c++14
else ifneq ($(filter c++17 gnu++17,$(CXXSTD)),)
  STD_FLAG := -std:c++17
else
  STD_FLAG := -std:c++20
endif

# MSVC_LEGACY=1 for Visual Studio 2015 (toolset v140), which predates
# -permissive- and -Zc:__cplusplus.
MSVC_LEGACY ?= 0
ifneq ($(MSVC_LEGACY),1)
  STD_FLAG += -Zc:__cplusplus
  CONFORMANCE_FLAG := -permissive-
endif

# The CRT and Winsock "deprecations" flag portable POSIX names; Pulse checks lengths itself.
WARN_FLAGS := -nologo -EHsc -utf-8 $(CONFORMANCE_FLAG) -W4 -D_CRT_SECURE_NO_WARNINGS -D_WINSOCK_DEPRECATED_NO_WARNINGS
ifeq ($(WERROR),1)
  WARN_FLAGS += -WX
endif

ifeq ($(BUILD),release)
  OPT_FLAGS := -O2 -DNDEBUG -MD
else ifeq ($(BUILD),debug)
  OPT_FLAGS := -Od -Zi -FS -MDd -RTC1
else ifeq ($(BUILD),asan)
  OPT_FLAGS := -O1 -Zi -FS -MD -fsanitize=address
else ifeq ($(BUILD),perf)
  OPT_FLAGS := -O2 -Oi -Ot -Gy -DNDEBUG -MD -GL
else
  $(error BUILD '$(BUILD)' is not available with MSVC: use release, debug, asan or perf)
endif
OPT_LDFLAGS :=
ifeq ($(BUILD),perf)
  OPT_LDFLAGS += -LTCG -OPT:REF -OPT:ICF
endif

ifeq ($(LTO),1)
  OPT_FLAGS += -GL
  OPT_LDFLAGS += -LTCG
endif

VIS_FLAGS :=
PIC_FLAG :=
SYS_LIBS := ws2_32.lib ntdll.lib iphlpapi.lib

STATIC_NAME := pulsenet_static.lib
SHARED_NAME := pulsenet.dll
SHARED_SYMLINKS :=
IMPORT_NAME := pulsenet.lib

ifeq ($(MSVC_LEGACY),1)
  sysinclude = -I$(1)
else
  sysinclude = -external:W0 -external:I$(1)
endif
compile = $(CXX) $(1) -c $(2) -Fo$(3)
archive = "$(MSVC_LIB)" -nologo -OUT:$(1) $(2)
link_shared = "$(MSVC_LINK)" -nologo -DLL $(OPT_LDFLAGS) -OUT:$(1) -IMPLIB:$(LIBDIR)/$(IMPORT_NAME) $(2) $(LDFLAGS) $(SYS_LIBS)
link_exe = "$(MSVC_LINK)" -nologo $(OPT_LDFLAGS) -OUT:$(1) $(2) $(LDFLAGS) $(LIBS) $(SYS_LIBS)
