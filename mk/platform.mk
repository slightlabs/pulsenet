# Platform detection (BP-05). Sets PLATFORM, BACKEND, EXE and DEFAULT_TOOLCHAIN.

ifeq ($(OS),Windows_NT)
  PLATFORM := windows
else
  UNAME_S := $(shell uname -s)
  ifeq ($(UNAME_S),Linux)
    PLATFORM := linux
  else ifeq ($(UNAME_S),Darwin)
    PLATFORM := macos
  else ifeq ($(UNAME_S),FreeBSD)
    PLATFORM := freebsd
  else
    $(error Unsupported platform '$(UNAME_S)': Pulse supports Linux, macOS, FreeBSD and Windows)
  endif
endif

# Readiness backend compiled from src/backend/<BACKEND>/ (EM-12).
# BACKEND=poll selects the portable poll() fallback on Linux, macOS and FreeBSD.
ifeq ($(PLATFORM),linux)
  DEFAULT_BACKEND := epoll
  DEFAULT_TOOLCHAIN := gcc
else ifeq ($(PLATFORM),windows)
  DEFAULT_BACKEND := afd
  DEFAULT_TOOLCHAIN := gcc
else
  DEFAULT_BACKEND := kqueue
  DEFAULT_TOOLCHAIN := clang
endif
ifeq ($(origin BACKEND),command line)
  ifeq ($(filter $(DEFAULT_BACKEND) poll,$(BACKEND)),)
    $(error Unknown BACKEND '$(BACKEND)' for $(PLATFORM): use $(DEFAULT_BACKEND) or poll)
  endif
  ifeq ($(PLATFORM)-$(BACKEND),windows-poll)
    $(error The poll() backend is POSIX only)
  endif
else
  BACKEND := $(DEFAULT_BACKEND)
endif
# A non-default backend builds into its own directory.
BACKEND_TAG := $(if $(filter $(DEFAULT_BACKEND),$(BACKEND)),,-$(BACKEND))

ifeq ($(PLATFORM),windows)
  EXE := .exe
else
  EXE :=
endif
