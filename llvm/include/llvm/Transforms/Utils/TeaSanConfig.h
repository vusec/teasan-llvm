#ifndef LLVM_TRANSFORMS_TEA_SAN_CONFIG_H
#define LLVM_TRANSFORMS_TEA_SAN_CONFIG_H

#define REDZONE_SIZE (16)

#define HANDLER_PATH ("/tmp/teasan_handler.bc")

// Signal method selection
#if 0
  #define TEA_SAN_DIVSD 1
#endif
#if 1
  #define TEA_SAN_PREFETCHNTA 1
#endif

// Check if exactly one method is selected
#if (TEA_SAN_DIVSD == TEA_SAN_PREFETCHNTA)
  #error "Please select only one signal method"
#endif

#endif // LLVM_TRANSFORMS_TEA_SAN_CONFIG_H
