/*
  TeaSan runtime wrapper for cool people
  Adapted from FloatZone https://www.vusec.net/projects/floatzone/
*/


#define _GNU_SOURCE // for non-POSIX RTLD_NEXT
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <malloc.h>
#include <fenv.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <execinfo.h>
#include <immintrin.h>
#include <x86intrin.h>
#include <setjmp.h>
#include <execinfo.h>
#include <wchar.h>
#include <pthread.h>
#include <sys/mman.h>

#include "../llvm/include/llvm/Transforms/Utils/TeaSanConfig.h"

#include "handlers.c"

#ifndef TEASAN_ENABLE_QUARANTINE
#define TEASAN_ENABLE_QUARANTINE 1
#endif

extern void (*__preinit_array_start []) (int, char **, char **);
extern void (*__preinit_array_end []) (int, char **, char **);
extern void (*__init_array_start []) (int, char **, char **);
extern void (*__init_array_end []) (int, char **, char **);

// TeaSan signal snippet
void __attribute__((section(".teasan_signal_section"), optnone)) teasan_signal() {
    asm volatile(
        "near_label:"
#if (TEA_SAN_DIVSD == 1)
        "divsd %xmm0, %xmm0\n"
#elif (TEA_SAN_PREFETCHNTA == 1)
        "prefetchnta (%rsp)\n"
#endif
        "jmp near_label\n"
        ".globl teasan_signal_end\n"
        "teasan_signal_end:"
    );
}

struct __attribute__((packed)) redzone {
  uint32_t rz[REDZONE_SIZE / sizeof(uint32_t)];
};

#ifndef TEASAN_MAGIC
#error "Please specify magic"
#endif
struct redzone redzone_s = {{
  TEASAN_MAGIC, TEASAN_MAGIC,
  TEASAN_MAGIC, TEASAN_MAGIC
}};

// FloatZone double-sided redzones on heap
static inline __attribute__((always_inline)) void apply_poison_underflow(void* ptr)
{
  *((struct redzone*)ptr) = redzone_s;
}

static inline __attribute__((always_inline)) void apply_poison_overflow_delta(void* ptr, size_t offset, size_t delta)
{
  void* poison = (void*) (((uint8_t *)ptr) + offset);
  *((struct redzone*)poison) = redzone_s;
}

// stack redzones (exceptions/longjmps)
uintptr_t g_stored_sp = 0;

// glibc symbols
void* __libc_malloc(size_t size);
void* __libc_calloc(size_t nmemb, size_t size);
void* __libc_realloc(void* ptr, size_t size);
void* __libc_free(void* ptr);

#if (TEASAN_ENABLE_QUARANTINE == 1)

#define QUARANTINE_SIZE_BYTES (256 * 1024 * 1024)
#define MIN_ALLOC_SIZE (REDZONE_SIZE * 2 + 8)

typedef struct Ring Ring;
  struct Ring {
  void* ptr;
  size_t size;
};

#define MAX_RING_ELEMS (QUARANTINE_SIZE_BYTES/MIN_ALLOC_SIZE)
Ring ring[MAX_RING_ELEMS];
// 5000 elements -> 256 MB allocated memory -> start clearing
size_t front = 0;
size_t rear = 0;
uint64_t quarantine_size = 0; // in bytes
pthread_mutex_t ring_lock;

void append_to_list(void *ptr, size_t size)
{
  // enqueue
  pthread_mutex_lock(&ring_lock);
  ring[rear].ptr = ptr;
  ring[rear].size = size;
  rear = rear + 1;
  if (rear == MAX_RING_ELEMS) {
    rear = 0;
  }

  // apply the poison (the first REDZONE_SIZE bytes (underflow) can be skipped)
  // the last 15 bytes are also guaranteed to be 0x8b
  // update quarantine size
  quarantine_size += size;
  pthread_mutex_unlock(&ring_lock);

  memset(((uint8_t*)ptr)+REDZONE_SIZE, TEASAN_MAGIC & 0xFF, size- (2 * REDZONE_SIZE));
}

void pop_last_from_list()
{
  void *ptr_to_clean;
  size_t size_to_clean;

  pthread_mutex_lock(&ring_lock);

  // dequeue
  if (front != rear) {
    ptr_to_clean = ring[front].ptr;
    size_to_clean = ring[front].size;
    quarantine_size -= ring[front].size;

    front = (front + 1);
    if (front == MAX_RING_ELEMS) {
      front = 0;
    }

    pthread_mutex_unlock(&ring_lock);

    memset(ptr_to_clean, 0, size_to_clean);
    __libc_free(ptr_to_clean);
  }
  else {
    // empty: set to zero
    quarantine_size = 0;
    pthread_mutex_unlock(&ring_lock);
  }
}

void add_to_quarantine(void* ptr, size_t size)
{
  append_to_list(ptr, size);

  while(quarantine_size > QUARANTINE_SIZE_BYTES){
    pop_last_from_list();
  }
}
#endif // TEASAN_ENABLE_QUARANTINE


// longjmp override
typedef void (*proto_longjmp)(jmp_buf env, int val);
typedef void (*proto_siglongjmp)(sigjmp_buf env, int val);
proto_longjmp __longjmp;
proto_siglongjmp __siglongjmp;

void __attribute__((noreturn)) longjmp(jmp_buf env, int val)
{
  // store sp in g_stored_sp before jmp
  asm volatile("movq %%rsp, %0\n" : "=r"(g_stored_sp));
  __longjmp(env, val);
  exit(-1);
}

void __attribute__((noreturn)) siglongjmp(sigjmp_buf env, int val)
{
  // store sp in g_stored_sp before jmp
  asm volatile("movq %%rsp, %0\n" : "=r"(g_stored_sp));
  __siglongjmp(env, val);
  exit(-1);
}

// exceptions override
typedef void (*proto_cxa_throw)(void *, void *, void (*) (void *));
proto_cxa_throw __og_cxa_throw;

void __cxa_throw (void *thrown_exception, void *pvtinfo, void (*dest)(void *))
{
  // store sp in g_stored_sp before throw exception
  asm volatile("movq %%rsp, %0\n" : "=r"(g_stored_sp));
  __og_cxa_throw(thrown_exception, pvtinfo, dest);
}

// current_sp = sp before call
// we do sp-8 to make sure the return address of clear_stack_on_jump remains intact
void __attribute__ ((noinline, disable_sanitizer_instrumentation)) clear_stack_on_jump(unsigned long current_sp)
{
  if(g_stored_sp == 0) return; // dont clear if old sp was never set yet
  memset((void*)g_stored_sp, 0, current_sp-g_stored_sp-8);
}

static inline __attribute__((always_inline)) void remove_poison_scan(void* ptr) 
{
    // assume ptr is already shifted back to the original start of the obj
    size_t sz = malloc_usable_size(ptr);

    // clear underflow redzone
    memset(ptr, 0, REDZONE_SIZE);

    // find the start of the overflow redzone
    uint8_t* b = ((uint8_t*)ptr) + sz;
    size_t i;
    for(i = REDZONE_SIZE; i < sz; i++){
        if(*(b-i) != 0x8b){
            break;
        }
    }
    // here *b-i == 0x89. clear overflow redzone
    memset(b-i, 0, i);
}

void* malloc(size_t size)
{
  if(size == 0) return NULL;

  size_t padded_size = REDZONE_SIZE + size + REDZONE_SIZE;
  uint8_t* ptr = __libc_malloc(padded_size);
  if(ptr == NULL) return NULL;

  apply_poison_underflow(ptr);
  size_t allocated_size = malloc_usable_size(ptr);

  ptr = ptr + REDZONE_SIZE; // shift by underflow redzone
  apply_poison_overflow_delta(ptr, size, allocated_size-padded_size);

  return (void *)ptr;
}

void* calloc(size_t nmemb, size_t size)
{
  // easier to pad calloc by relying on malloc
  size_t total_size = nmemb * size;

  size_t padded_size = REDZONE_SIZE + total_size + REDZONE_SIZE;
  uint8_t* ptr = __libc_malloc(padded_size);
  if(ptr == NULL) return NULL;

  apply_poison_underflow(ptr);
  size_t allocated_size = malloc_usable_size(ptr);

  ptr = ptr + REDZONE_SIZE; // shift by underflow redzone
  memset(ptr, 0, total_size); // zero out (calloc)
  apply_poison_overflow_delta(ptr, total_size, allocated_size-padded_size);

  return (void *)ptr;
}

void* realloc(void *ptr, size_t size)
{
  if(ptr == NULL){
    return malloc(size);
  }

  if(size == 0){
    free(ptr);
    return NULL;
  }

  // recover original address
  ptr = ptr - REDZONE_SIZE;

  // make sure the old redzone does not get copied to the new object
  remove_poison_scan(ptr);

  size_t padded_size = REDZONE_SIZE + size + REDZONE_SIZE;
  void* reptr = __libc_realloc(ptr, padded_size);
  if(reptr == NULL) return NULL;

  apply_poison_underflow(reptr);
  size_t allocated_size = malloc_usable_size(reptr);

  reptr = reptr + REDZONE_SIZE; // shift by underflow redzone
  apply_poison_overflow_delta(reptr, size, allocated_size-padded_size);

  return reptr;
}

void free(void* ptr)
{
  if (ptr == NULL) return;

  uint64_t *tmp = (uint64_t *)((uintptr_t)ptr - REDZONE_SIZE);

  // Check full 8 bytes of magic to avoid false positives from heap addresses
  bool is_malloc = (((uint32_t *)tmp)[0] == TEASAN_MAGIC && ((uint32_t *)tmp)[1] == TEASAN_MAGIC);

  if (!is_malloc) {
    // posix_memalign: orig_ptr stored at ptr - REDZONE_SIZE
    ptr = (void *)(*tmp);
  } else {
    // plain malloc: raw allocation starts exactly REDZONE_SIZE before ptr
    ptr = (void *)tmp;
  }

#if (TEASAN_ENABLE_QUARANTINE == 1)
  add_to_quarantine(ptr, malloc_usable_size(ptr));
#else
  remove_poison_scan(ptr);
  __libc_free(ptr);
#endif

  return;
}

void exit(int status) {
  _exit(status);
}

typedef int (*proto_posix_memalign)(void **memptr, size_t alignment, size_t size);
proto_posix_memalign __posix_memalign;

int __attribute__((disable_sanitizer_instrumentation)) posix_memalign(void **memptr, size_t alignment, size_t size)
{
  /*
  [optional padding] [orig_ptr (8B)] [left redzone (8B)] [object (aligned)] [right redzone (16B)]
  */
  // posix_memalign requires power-of-2 alignment, multiple of sizeof(void*)
  if (alignment < sizeof(void*) || (alignment & (alignment - 1)) != 0)
    return 22; // EINVAL

  void *raw = __libc_malloc(REDZONE_SIZE + alignment + size + REDZONE_SIZE);
  if (raw == NULL) {
    *memptr = NULL;
    return 12; // ENOMEM
  }

  uintptr_t min_start = (uintptr_t)raw + REDZONE_SIZE;
  uintptr_t aligned   = (min_start + alignment - 1) & ~(alignment - 1);

  *((uint64_t *)(aligned - REDZONE_SIZE))                            = (uint64_t)raw;
  *((uint32_t *)(aligned - REDZONE_SIZE/2))                          = TEASAN_MAGIC;
  *((uint32_t *)(aligned - REDZONE_SIZE/2 + sizeof(uint32_t)))       = TEASAN_MAGIC;
  *((struct redzone *)(aligned + size))                              = redzone_s;

  *memptr = (void *)aligned;
  return 0;
}

typedef int (*main_t)(int, char, char);
typedef int (*libc_start_main_t)(main_t main, int argc, char** ubp_av,
void (*init)(void), void (*fini)(void), void (*rtld_fini)(void), void* stack_end);
int __libc_start_main(main_t main, int argc, char** ubp_av,
  void (*init)(void), void (*fini)(void), void (*rtld_fini)(void), void* stack_end)
{
  libc_start_main_t og_libc_start_main = (libc_start_main_t)dlsym(RTLD_NEXT, "__libc_start_main");

  __longjmp = (proto_longjmp) dlsym(RTLD_NEXT, "longjmp");
  __siglongjmp = (proto_siglongjmp) dlsym(RTLD_NEXT, "siglongjmp");
  __og_cxa_throw = (proto_cxa_throw) dlsym(RTLD_NEXT, "__cxa_throw");
  __posix_memalign = (proto_posix_memalign) dlsym(RTLD_NEXT, "posix_memalign");

  return og_libc_start_main(main, argc, ubp_av, init, fini, rtld_fini, stack_end);
}

// Controlled range section for backend
__asm__ (
    ".section teasan_controlled_range, \"awx\"\n\t"
    ".p2align 12, 0x00\n\t"

    ".fill 0x200000, 1, 0x90\n\t"
    ".previous\n\t"
);

