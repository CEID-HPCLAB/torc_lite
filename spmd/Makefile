all: spmd_test bench_lb

spmd_test: spmd_test.c
	mpicc -I../include spmd_test.c -L../src -ltorc -lpthread -lm -o spmd_test


CFLAGS=-Xpreprocessor -fopenmp -I/opt/homebrew/opt/openblas/include -I/opt/homebrew/opt/libomp/include 
LDFLAGS=-L/opt/homebrew/opt/libomp/lib -lomp -L/opt/homebrew/opt/openblas/lib

bench_lb: bench_lb.c
	mpicc -I../include $(CFLAGS) bench_lb.c -L../src -ltorc -lpthread -lm -lopenblas $(LDFLAGS) -o bench_lb



clean:
	rm -f spmd_test bench_lb
	rm -rf *.dSYM

