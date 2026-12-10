all: spmd_test bench_lb

spmd_test: spmd_test.c
	mpicc -I../include spmd_test.c -L../src -ltorc -lpthread -lm -o spmd_test

bench_lb: bench_lb.c
	mpicc -I../include -I/opt/homebrew/opt/openblas/include bench_lb.c -L../src -ltorc -lpthread -lm -L/opt/homebrew/opt/openblas/lib -lopenblas -o bench_lb

clean:
	rm -f spmd_test bench_lb
	rm -rf *.dSYM

