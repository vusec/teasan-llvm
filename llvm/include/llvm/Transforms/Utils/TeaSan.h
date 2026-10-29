#ifndef LLVM_TRANSFORMS_TEA_SAN_H
#define LLVM_TRANSFORMS_TEA_SAN_H

#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Transforms/Utils/TeaSanConfig.h"

// Returns true if the given mode is activated
bool HasTeaSanMode(llvm::StringRef m);

// Returns the TeaSan magic value
uint32_t GetTeaSanMagic();

// Returns true if TeaSan is enabled
bool IsTeaSanEnabled();

// Returns the absolute path from the given relative path
std::string GetAbsolutePath(llvm::StringRef Path);

// Returns the hash of a modules based on its absolute path
uint64_t GetHash(std::string ModuleId);

// Print hex number nicely
std::string GetHexStringNoInd(uint32_t value);

namespace llvm {

class TeaSanPass : public PassInfoMixin<TeaSanPass> {
public:
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &MAM);

  static bool isRequired() { return true; }

private:
  // Instrumentation
  void insertCanaryLoad(LLVMContext &C, Instruction *InsertionPoint);
  void instrumentCall(Function &F, CallBase *CB);
  void instrumentLoad(Module *M, LoadInst *LI, uint64_t FuncHash, size_t *LoadIdx);
  void markAsTeaSan(Instruction *I);
  void restoreCanary(LLVMContext &C, CallBase *CB);
  void visitor(Function &F, FunctionAnalysisManager &FAM);

  // Speculation Handler Utilities
  void insertSpecHandler(Module *M, BranchInst *BI, uint64_t FuncHash, size_t *BranchIdx);
  void specHandlerSetup(Module *M);
  void specHandlerCleanup(Module *M);
};

} // namespace llvm

#endif // LLVM_TRANSFORMS_TEA_SAN_H
