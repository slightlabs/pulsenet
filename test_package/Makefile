# Consumer build used by test_package/conanfile.py. Conan provides CPPFLAGS,
# CXXFLAGS, LDFLAGS and LIBS for the pulse package.
SRCDIR ?= .
TOOLCHAIN ?= gnu

ifeq ($(TOOLCHAIN),msvc)
ifeq ($(origin CXX),default)
  CXX := cl
endif
test_package: $(SRCDIR)/main.cpp
	$(CXX) -nologo -EHsc $(CPPFLAGS) $(CXXFLAGS) $< -Fe$@ -link $(LDFLAGS) $(LIBS)
else
test_package: $(SRCDIR)/main.cpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@ $(LDFLAGS) $(LIBS)
endif
