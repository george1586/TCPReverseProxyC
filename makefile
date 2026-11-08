CXX = g++
CXXFLAGS = -std=c++17 -Wall -Wextra -Wpedantic -g
PROGRAMS = revproxy server1 server2 server3 client1 client2 client3 client4

.PHONY: all clean test
all: $(PROGRAMS)

revproxy server1 server2 server3: tcp_runtime.hpp

$(PROGRAMS): %: %.cpp
	$(CXX) $(CXXFLAGS) $< -o $@

test: all
	python3 tests/integration.py

clean:
	rm -f $(PROGRAMS)
