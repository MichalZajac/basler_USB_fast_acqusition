CXX := g++
CXXFLAGS := -O3 -DNDEBUG -std=gnu++17 -Wall -Wextra -Wpedantic -pthread $(shell /opt/pylon/bin/pylon-config --cflags)
LDFLAGS := -pthread -ldl $(shell /opt/pylon/bin/pylon-config --libs) $(shell /opt/pylon/bin/pylon-config --libs-rpath)

TARGET := basler_dual_display
SOURCES := main.cpp

.PHONY: all clean run

all: $(TARGET)

$(TARGET): $(SOURCES)
	$(CXX) $(CXXFLAGS) -o $@ $(SOURCES) $(LDFLAGS)

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)
