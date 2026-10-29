#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <x86intrin.h>

/* == Config Options == */

// 0: Don't extend window | 1: Extend window using sandrone snippet
#define EXTEND_WINDOW 0

// 0: Don't train branch predictor | 1: Train branch predictor
#define TRAINING 0

// Number of training iterations to use
#define TRAINING_ITERATIONS 5

// 0: Use 4 byte load | 1: Use 8 byte load
#define USE_8BYTE_LOAD 1

// 0: Don't trigger UAF | 1: Trigger UAF
#define TRIGGER_UAF 0

/* -- Config Options -- */

// Limit for spectre v1 access
#define ARRAY_SIZE 4
size_t limit = ARRAY_SIZE;


uint8_t *reload_buffer = NULL;


void dummy_tfp(void)
{
	return;
}

typedef void (*tfp)(void);
#if USE_8BYTE_LOAD == 1
tfp global_array[ARRAY_SIZE] = {&dummy_tfp, &dummy_tfp, &dummy_tfp, &dummy_tfp};
#else
tfp global_array[ARRAY_SIZE] = {&dummy_tfp, &dummy_tfp, &dummy_tfp, &dummy_tfp};
#endif



static __always_inline __attribute__((always_inline)) void maccess(void *p) {
  *(volatile unsigned char *)p;
}

void victim(size_t *index) {
#if USE_8_BYTE_LOAD == 1
  volatile uint64_t result = 0;
#else
  volatile uint32_t result = 0;
#endif

  if (*index < limit) {
    // Perform global_array access
    volatile tfp t = (tfp) global_array[*index];
    t();
  }
}

void __attribute__((noinline)) __attribute__((optnone)) call_victim(size_t *index) {
#if EXTEND_WINDOW == 1
  // Reset PHT
  asm volatile (
    ".rept 200\n"
    "jmp 1f\n"
    "1:\n"
    ".endr\n"
  );
#endif

  victim(index);
}

void __attribute__((optnone)) speculate() {
  size_t hits = 0;
  size_t *index = (size_t *) mmap(0x00, 0x1000,
                                  PROT_READ | PROT_WRITE,
                                  MAP_ANONYMOUS | MAP_PRIVATE,
                                  -1,
                                  0x00);

  // Set index to 0 for training
  *index = 0;
  _mm_mfence();

  // Training
#if TRAINING == 1
  for (size_t i = 0; i < TRAINING_ITERATIONS; i++) {
    _mm_mfence();
    call_victim(index);
  }
#endif

  // Set index to 4 for the attack (out-of-bounds)
  *index = ARRAY_SIZE + 1;
  _mm_mfence();

#if EXTEND_WINDOW == 1
  // Prepare attack
  _mm_clflush(&limit);
  _mm_clflush(index);
  _mm_mfence();
#endif

  // Call victim, which should speculate
  call_victim(index);

  // Free memory
  munmap(index, 0x1000);
}

#if (TRIGGER_UAF == 1)
__attribute__ ((noinline))
void access_ptr(void *ptr, bool freed) {
  volatile uint64_t result = 0;

  if (freed == false) {
    result = * (uint64_t *) ptr;
  }
}
#endif

int main(int argc, char **argv) {
  reload_buffer = (uint8_t *) mmap((void *) 0x73746172000, 0x1000,
                                PROT_READ | PROT_WRITE | PROT_EXEC,
                                MAP_ANONYMOUS | MAP_PRIVATE | MAP_POPULATE | MAP_FIXED,
                                -1,
                                0x00);

  

  perror("mmap");
  assert(reload_buffer != MAP_FAILED);
  //memset(reload_buffer, 0x42, 0x1000);
#if (TRIGGER_UAF == 1)
  uint64_t *ptr = malloc(8);
  volatile bool freed = false;

  for (int i = 0; i < 3; i++) {
    access_ptr(ptr, freed);
  }

  free(ptr);
  freed = true;
  _mm_mfence();

  access_ptr(ptr, freed);
#else
  if (argc != 2) {
    fprintf(stderr, "Usage: %s <iterations>\n", argv[0]);
    return -22;
  }

  for (size_t i = 0; i < atoi(argv[1]); i++) {
    speculate();
  }
#endif

  return EXIT_SUCCESS;
}
