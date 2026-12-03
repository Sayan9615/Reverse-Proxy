GCC := gcc
FLAGS := -Wall -pthread
LDFLAGS := -pthread -lrt

TARGET = proxy_server
BACKEND_TARGET = backend_dummy

SRCS = src/main.c src/config.c src/health.c src/balancer.c src/proxy.c src/logger.c
BACKEND_SRCS = src/backend_dummy.c

all: $(TARGET) $(BACKEND_TARGET)

$(TARGET): $(SRCS)
	$(GCC) $(FLAGS) $^ -o $@ $(LDFLAGS)

$(BACKEND_TARGET): $(BACKEND_SRCS)
	$(GCC) -Wall $^ -o $@

.PHONY: clean

clean:
	rm -f $(TARGET) $(BACKEND_TARGET) proxy.log
