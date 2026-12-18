CXXFLAGS ?= -O2
GTK_FLAGS := $(shell pkg-config --cflags gtk+-3.0 gio-unix-2.0)
GTK_LIBS := $(shell pkg-config --libs gtk+-3.0 gio-unix-2.0)

spotlight: spotlight.cpp calculator.hpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -Wall -Wextra -Wpedantic $(GTK_FLAGS) $(LDFLAGS) -o $@ spotlight.cpp $(GTK_LIBS)
