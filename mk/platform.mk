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
ifeq ($(PLATFORM),linux)
  BACKEND := epoll
  DEFAULT_TOOLCHAIN := gcc
else ifeq ($(PLATFORM),windows)
  BACKEND := afd
  DEFAULT_TOOLCHAIN := gcc
else
  BACKEND := kqueue
  DEFAULT_TOOLCHAIN := clang
endif

ifeq ($(PLATFORM),windows)
  EXE := .exe
else
  EXE :=
endif
