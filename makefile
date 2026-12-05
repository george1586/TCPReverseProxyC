CXX = g++
CXXFLAGS = -std=c++17 -Wall -Wextra -Wpedantic -g -pthread
LDLIBS = -lssl -lcrypto
PROGRAMS = revproxy server1 server2 server3 client1 client2 client3 client4

.PHONY: all clean test
all: $(PROGRAMS)

revproxy server1 server2 server3: tcp_runtime.hpp health_monitor.hpp proxy_config.hpp tls_transport.hpp

$(PROGRAMS): %: %.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDLIBS)

test: all
	python3 tests/integration.py
	python3 tests/extensions.py

clean:
	rm -f $(PROGRAMS)
