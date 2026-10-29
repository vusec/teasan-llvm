#ifndef LLVM_TRANSFORMS_TEA_SAN_HANDLER_H
#define LLVM_TRANSFORMS_TEA_SAN_HANDLER_H

#include "llvm/IR/Module.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Instructions.h"

#include <functional>
#include <string>
#include <unordered_map>

/* == Speculation Handler Configuration ==*/

struct TeaSanHandlerConfig {
  // Whether this handler should be inlined
  bool is_inline;

  // Whether this handler requires leaking of additional data
  bool is_leaking;

  std::function<void(llvm::Module *M, llvm::BranchInst *BI)> insert_cb;
};


#endif // LLVM_TRANSFORMS_TEA_SAN_HANDLER_H
