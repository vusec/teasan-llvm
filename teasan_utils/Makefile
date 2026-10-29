DEFAULT_C=../build/bin/clang
all: libteasan.a teasan_handler.bc

libteasan.a: runtime.c
	${DEFAULT_C} -c runtime.c -o libteasan.o -O2 -g ${CFLAGS}
	ar -rcs libteasan.a libteasan.o

teasan_handler.bc: handlers.c
	${DEFAULT_C} -O2 -emit-llvm -c handlers.c -o teasan_handler.bc -mclflushopt

clean:
	rm -f *.a *.o *.bc
