# powerMonitor 2: one C file, built with gcc against the NVML of the CUDA toolkit.
# CUDA_HOME can be given on the command line, e.g.
#   make CUDA_HOME=/opt/share/libs/intel/nvidia/cuda-12.3.2

CUDA_HOME ?= /usr/local/cuda
CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -std=c11 -I$(CUDA_HOME)/include
# The library in lib64/stubs is needed only to link the program: at run time the libnvidia-ml.so.1 of the driver
# installed on the node is used
LDFLAGS = -L$(CUDA_HOME)/lib64/stubs
LDLIBS  = -lnvidia-ml

.PHONY: all clean

all: bin/powerMonitor

bin/powerMonitor: src/powerMonitor.c
	mkdir -p bin
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

clean:
	rm -rf bin
