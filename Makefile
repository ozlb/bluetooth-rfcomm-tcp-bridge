CXX ?= g++
CXXFLAGS ?= -O2 -g
WARNINGS = -Wall -Wextra -Wpedantic
SOURCES = src/main.cpp src/relay.cpp
HEADERS = src/relay.hpp
TARGET = bin/rfcomm-tcp-bridge
PREFIX ?= /usr/local
BROKER_PORT ?= 1883

.PHONY: all test test-mqtt pair install clean
all: $(TARGET)

$(TARGET): $(SOURCES) $(HEADERS)
	mkdir -p bin
	$(CXX) $(CXXFLAGS) $(WARNINGS) -std=c++17 -pthread $(SOURCES) -lbluetooth -o $@

# These tests use loopback TCP in place of the Bluetooth radio.
test: $(TARGET)
	python3 tests/test_bridge.py --binary ./$(TARGET)

# Optional integration test against an anonymous local MQTT broker.
test-mqtt: $(TARGET)
	python3 tests/test_mqtt.py --binary ./$(TARGET) --broker-port $(BROKER_PORT)

# Pair this host with PEER_MAC once; BlueZ stores the bond for later starts.
pair:
	@test -n "$(PEER_MAC)" || { echo "Usage: make pair PEER_MAC=AA:BB:CC:DD:EE:FF"; exit 2; }
	sh scripts/pair-peer.sh "$(PEER_MAC)"

install: $(TARGET)
	install -D -m 0755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/rfcomm-tcp-bridge

clean:
	rm -f $(TARGET)
