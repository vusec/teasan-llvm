#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DebugLoc.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Module.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Linker/Linker.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/TeaSan.h"
#include "llvm/Transforms/Utils/TeaSanHandler.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

#include <algorithm>
#include <iostream>

using namespace llvm;

// Import Speculation Handler config
extern std::unordered_map<std::string, TeaSanHandlerConfig> Handlers;

/* == Command line options == */

// Enable/Disable TeaSan
cl::opt<bool> ClEnableTeaSan("teasan", cl::desc("Enable TeaSan"));

// Type of speculation handler to use for branch instrumentation
cl::opt<std::string> ClTeaSanHandler(
  "teasan-handler",
  cl::desc("Type of extension/diversion to use for branch instrumentation"),
  cl::init("teasan_handler_divert_smc")
);

// Magic value/address to use for sanitizer snippet
cl::opt<uint32_t> ClTeaSanMagic(
  "teasan-magic",
  cl::desc("Address of TeaSan signal snippet"),
  cl::value_desc("hex32"),
  cl::init(0x00)
);

// Debug switches
cl::opt<bool> ClTeaSanNoLoads("teasan-no-loads",  cl::desc("Disable Load instrumentation"));
cl::opt<bool> ClTeaSanNoCalls("teasan-no-calls",  cl::desc("Disable Call instrumentation"));
cl::opt<bool> ClTeaSanNoBranches("teasan-no-branches", cl::desc("Disable Branch instrumentation"));

/* -- Command line options -- */

bool HasTeaSanMode(StringRef m) {
  return StringRef(getenv("TEASAN_MODE")).contains(m);
}

uint32_t GetTeaSanMagic() {
  if (ClTeaSanMagic.getNumOccurrences() == 0) {
    report_fatal_error("[TEASAN] Missing mandatory argument: -mllvm -teasan-magic=0x...");
  }
  return ClTeaSanMagic;
}

std::string GetAbsolutePath(StringRef Path) {
  SmallString<512> absolute_path = Path;
  sys::fs::make_absolute(absolute_path);

  return absolute_path.str().str();
}

uint64_t GetHash(std::string ModuleId) {
  std::string abs_path = GetAbsolutePath(StringRef(ModuleId));
  std::string unique_name = abs_path;
  std::replace(unique_name.begin(), unique_name.end(), '/', '_');

  return hash_value(unique_name);
}

std::string GetHexStringNoInd(uint32_t value) {
    char temp[32];
    sprintf(temp, "%08X", value);

    return std::string(temp);
}

// Gets or creates a unique file ID for debug info and inserts it as a global if it does not exist yet
static uint64_t GetOrCreateFileId(Module &M, DIFile *File) {
  // Build the absolute path; getFilename() is often relative to getDirectory()
  SmallString<256> Path;
  StringRef Dir = File->getDirectory(), Name = File->getFilename();
  if (sys::path::is_absolute(Name) || Dir.empty()) Path = Name;
  else { Path = Dir; sys::path::append(Path, Name); }
  sys::path::remove_dots(Path, true);

  uint64_t id = GetHash(std::string(Path.str()));
  std::string GVName = "__teasan_file_" + GetHexStringNoInd(id);

  // Already emitted in this module (or by an earlier load in the same file)
  if (M.getNamedValue(GVName)) return id;

  Constant *Str = ConstantDataArray::getString(M.getContext(), Path, /*AddNull=*/true);
  auto *GV = new GlobalVariable(M, Str->getType(), /*isConstant=*/true,
                                GlobalValue::LinkOnceODRLinkage, Str, GVName);
  GV->setComdat(M.getOrInsertComdat(GVName));        // dedup identical copies at link time
  GV->setSection(".teasan_files");
  GV->setAlignment(Align(1));
  GV->setVisibility(GlobalValue::HiddenVisibility);
  appendToUsed(M, {GV});
  return id;
}

bool IsTeaSanEnabled() {
  return ClEnableTeaSan;
}

void TeaSanPass::restoreCanary(LLVMContext &C, CallBase *CB) {
  if (!CB->getNextNode()) {
    // A tail call or an invoke terminates its block: there is no fallthrough
    // instruction of ours left to protect in this function after it returns
    // (a musttail call hands off entirely; an invoke's normal-return edge
    // continues in a different block, which gets its own canary reload where
    // needed), so skipping the restore here is safe rather than fatal.
    if (HasTeaSanMode("verbose")) {
      outs() << "  |~ Skipping canary restore, call has no fallthrough (tail call/invoke)\n";
    }
    return;
  }

  // Restore canary register after call
  this->insertCanaryLoad(C, CB->getNextNode());
}

/* Checks if an intrinsic can compile to a libc call. */
static bool isLibCIntrinsic(Function *Callee) {
  if (!Callee->isIntrinsic()) {
    return false;
  }
  auto IID = Callee->getIntrinsicID();
  auto Name = Intrinsic::getBaseName(IID);
  // Intrinsics that can compile to libc calls are:
  // - llvm.mem{set,cpy,move} _without_ .inline.
  // - llvm.sincospi (https://llvm.org/docs/LangRef.html#id630)
  return (Name.starts_with("llvm.mem") && !Name.contains(".inline")) || Name.starts_with("llvm.sincospi");
}

void TeaSanPass::instrumentCall(Function &F, CallBase *CB) {
  LLVMContext &C = CB->getContext();
  Function *Callee = CB->getCalledFunction();

  // External library call
  if (Callee && (!Callee->isIntrinsic() || isLibCIntrinsic(Callee))) {
    if (Callee->isDeclaration() && Callee->hasExternalLinkage()) {
      if (HasTeaSanMode("verbose")) {
        outs() << "  |~ Hooking call to " << Callee->getName() << " to restore canary afterwards\n";
      }
      this->restoreCanary(C, CB);
    }
  }

  // Inline assembly call
  if (CB->isInlineAsm()) {
    if (HasTeaSanMode("verbose")) {
      outs() << "  |- Hooking inline assembly call to restore canary afterwards\n";
    }
    this->restoreCanary(C, CB);
  }
}

void TeaSanPass::insertCanaryLoad(LLVMContext &C, Instruction *InsertionPoint) {
  std::string canary = "0x" + utohexstr(GetTeaSanMagic());

  // move canary value to canary/signal register
  std::string asm_snippet = "";
  asm_snippet += "movabsq $$" + canary  + ", %r10;\n";
  InlineAsm *IA = InlineAsm::get(
    FunctionType::get(Type::getVoidTy(C), {}, false),
    asm_snippet,
    "~{r10}",
    true
    );
  IRBuilder<> BuilderPos(InsertionPoint);
  CallInst *CI = BuilderPos.CreateCall(IA, {});

  // Mark with metadata to prevent further instrumentation
  this->markAsTeaSan(CI);
}

void TeaSanPass::insertSpecHandler(Module *M, BranchInst *BI, uint64_t FuncHash, size_t *BranchIdx) {
  LLVMContext &C = BI->getContext();
  IRBuilder<> Builder(BI);
  CallInst *CI;
  FunctionCallee spec_handler = M->getFunction(ClTeaSanHandler);
  std::vector<llvm::Value *> args = {BI->getCondition()};

  // Non inlined functions require a prototype
  if (Handlers[ClTeaSanHandler].is_inline == false) {
    spec_handler = M->getOrInsertFunction(
      ClTeaSanHandler,
      FunctionType::get(Type::getInt1Ty(C), {Type::getInt1Ty(C), Type::getInt64Ty(C)}, false)
    );
  };

  // Spec handlers that leak via registers require a second argument
  uint64_t leak = 0x00;
  if (Handlers[ClTeaSanHandler].is_leaking == true) {
    // Build leaked value and add it to argument array
    leak |= (uint64_t) FuncHash << 40;
    leak |= (uint64_t) ((uint8_t) *BranchIdx) << 32;

    if (leak == 0x00) {
      report_fatal_error("[TEASAN] Function ID hash is 0x00!");
    }

    args.push_back(ConstantInt::get(Type::getInt64Ty(C), leak));
  }

  // - Label this branch
  uint64_t branch_label = 0x00;
  branch_label |= (uint64_t) FuncHash << 8;
  branch_label |= (uint64_t) ((uint8_t) *BranchIdx);
  std::string label = "__teasan_brnc_" + GetHexStringNoInd(branch_label);

  std::string asm_snippet = "1:\n\t.set " + label + ", 1b\n";

  // Define types
  Type *vType = Type::getVoidTy(C);
  FunctionType *functionType = FunctionType::get(vType, {vType}, false);

  // Create inline assembly
  InlineAsm *IA = InlineAsm::get(
    functionType,
    asm_snippet,
    "",
    true
    );

  // Insert label TODO: mark as teasan
  Builder.CreateCall(IA, {});

  // Insert call and replace existing condition
  CI = Builder.CreateCall(spec_handler, args);
  BI->setCondition(CI);

  // Ensure inlining if applicable
  if (Handlers[ClTeaSanHandler].is_inline == true) {
    InlineFunctionInfo IFI;
    InlineFunction(*CI, IFI);
  }

  // Mark inserted call
  this->markAsTeaSan(CI);

  // Execute callback for speculation handler
  Handlers[ClTeaSanHandler].insert_cb(M, BI);

  if (HasTeaSanMode("verbose")) {
    outs() << "  |~ Branch #" << llvm::format("%04x", *BranchIdx) << " instrumented";

    // Get location in source
    if (const auto &loc = BI->getDebugLoc()) {
      if (loc && loc.get()) {
        std::string branch_loc;
        branch_loc += std::string(loc.get()->getFilename()) + ":";
        branch_loc += std::to_string(loc.getLine()) + ":";
        branch_loc += std::to_string(loc.getCol());

        outs() << " @ " << branch_loc << "\n";

        for (const auto *_loc = loc->getInlinedAt(); _loc != nullptr; _loc = _loc->getInlinedAt()) {
          std::string inline_branch_loc;
          inline_branch_loc += std::string(_loc->getFilename()) + ":";
          inline_branch_loc += std::to_string(_loc->getLine());

          outs() << "     |- Inlined @ " << inline_branch_loc << "\n";
        }
      }
    } else {
      outs() << "\n";
    }
  }
}


void TeaSanPass::instrumentLoad(Module *M, LoadInst *LI, uint64_t FuncHash, size_t *LoadIdx) {
  LLVMContext &C = LI->getContext();

  // 1- and 2-byte loads are not implemented due to scope
  if (DataLayout().getTypeStoreSize(LI->getType()) != 8 && DataLayout().getTypeStoreSize(LI->getType()) != 4) {
    if (HasTeaSanMode("verbose")) {
      outs() << "  |- Load   #" << llvm::format("%04x", *LoadIdx) << " not instrumented because of size\n";
    }
    return;
  }

  // Vector and struct loads are not in scope
  // TODO: Implement properly if in scope
  if (LI->getType()->isVectorTy() || LI->getType()->isStructTy()) {
    if (HasTeaSanMode("verbose")) {
      outs() << "  |- Load   #" << llvm::format("%04x", *LoadIdx) << " not instrumented because of type\n";
    }
    return;
  }

  // Define types
  Type *lType = LI->getType();
  Type *vType = Type::getVoidTy(C);
  FunctionType *functionType = FunctionType::get(vType, {lType}, false);
  std::string canary = "0x" + utohexstr(GetTeaSanMagic());

  // Compute generic load label
  uint64_t load_label = 0x00;
  load_label |= (uint64_t) FuncHash << 8;
  load_label |= (uint64_t) ((uint8_t) *LoadIdx);

  // Insert pre-label for faster finding
  std::string pre = "2:\n\t.set __teasan_ldpc_" + GetHexStringNoInd(load_label) + ", 2b\n";
  InlineAsm *PreIA = InlineAsm::get(FunctionType::get(vType, false), pre, "", true);
  IRBuilder<> PreBuilder(LI);
  PreBuilder.CreateCall(PreIA);

  // Source location of the load itself, 0 when there is no debug info.
  // Taken from the load's own DebugLoc so inlined loads keep their real file
  uint32_t fileid = 0, line = 0, col = 0;
  if (const DebugLoc &DL = LI->getDebugLoc()) {
    line   = DL.getLine();
    col    = DL.getCol();
    fileid = GetOrCreateFileId(*LI->getModule(), DL->getFile());
  }

  // + Construct Assembly Snippet
  std::string asm_snippet = "";

  // - Label this loads instrumentation, including debug info for it
  std::string label = "";
  label += "__teasan_load_";
  label += GetHexStringNoInd(load_label) + "_";
  label += GetHexStringNoInd(fileid) + "_";
  label += GetHexStringNoInd(line) + "_";
  label += GetHexStringNoInd(col);

  asm_snippet += "1:\n\t.set " + label + ", 1b\n";

  // - Set up egress point for this load
  asm_snippet += "lea 0x0A(%rip), %r11;\n";

  // - Indirect Jump Trickery
  asm_snippet += "cmp %r10d, $0\n";
  asm_snippet += "cmove %r10, %r11;\n";
  asm_snippet += "jmp *%r11;\n";

  // Create inline assembly
  InlineAsm *IA = InlineAsm::get(
    functionType,
    asm_snippet,
    "r,~{flags}",
    true
    );

  // Insert after load
  IRBuilder<> Builder(LI->getNextNode());

  // Convert floating pointer types to integers
  Value *LoadedVal = LI;
  if (LI->getType()->isFloatingPointTy()) {
    Type *LVT = Builder.getIntNTy(DataLayout().getTypeStoreSizeInBits(LI->getType()));
    LoadedVal = Builder.CreateBitCast(LI, LVT, "float_to_int");
  }

  // Insert actual load, truncate for 8 byte loads to 4 bytes
  if (DataLayout().getTypeStoreSize(LI->getType()) == 8) {
    CallInst *CI = Builder.CreateCall(IA, {Builder.CreateTrunc(LoadedVal, Type::getInt32Ty(C))});
    this->markAsTeaSan(CI);
  } else {
    CallInst *CI = Builder.CreateCall(IA, {LoadedVal});
    this->markAsTeaSan(CI);
  }

  if (HasTeaSanMode("verbose")) {
    outs() << "  |- Load   #" << llvm::format("%04x", *LoadIdx) << " instrumented";

    // Get location in source
    if (const auto &loc = LI->getDebugLoc()) {
      if (loc && loc.get()) {
        std::string load_loc;
        load_loc += std::string(loc.get()->getFilename()) + ":";
        load_loc += std::to_string(loc.getLine()) + ":";
        load_loc += std::to_string(loc.getCol());

        outs() << " @ " << load_loc << "\n";

        for (const auto *_loc = loc->getInlinedAt(); _loc != nullptr; _loc = _loc->getInlinedAt()) {
          std::string inline_load_loc;
          inline_load_loc += std::string(_loc->getFilename()) + ":";
          inline_load_loc += std::to_string(_loc->getLine());

          outs() << "     |- Inlined @ " << inline_load_loc << "\n";
        }
      }
    } else {
      outs() << "\n";
    }
  }

  // Increment load counter for in-scope loads
  *LoadIdx += 1;
}

void TeaSanPass::markAsTeaSan(Instruction *I) {
  LLVMContext &C = I->getContext();

  // Add metadata to prevent further instrumentation (by us)
  I->setMetadata(C.getMDKindID("teasan_metadata"), MDNode::get(C, {}));
}

void TeaSanPass::specHandlerSetup(Module *M) {
  LLVMContext &C = M->getContext();

  // Check if we have an entry in the handler config
  if (Handlers.find(ClTeaSanHandler) == Handlers.end()) {
    report_fatal_error("[TEASAN] Missing configuration for chosen speculation handler");
  }

  // For inline handlers: Load speculation handler from bitcode and parse it
  // Otherwise we can't inline properly later on
  if (Handlers[ClTeaSanHandler].is_inline == true) {
    auto buf = MemoryBuffer::getFile(HANDLER_PATH);

    if (!buf) {
      report_fatal_error("[TEASAN] Missing handler bitcode file in /tmp");
    }

    auto bitcode = parseBitcodeFile(buf->get()->getMemBufferRef(), C);
    std::unique_ptr<Module> handler_module = std::move(*bitcode);
    if (!bitcode || !handler_module) {
      report_fatal_error("[TEASAN] Loading of speculation handler from bitcode failed");
    }

    // Remove unused handler functions
    for (auto it = handler_module->begin(), end = handler_module->end(); it != end; ) {
      Function &F = *it++;

      if ((F.getName() != ClTeaSanHandler) && !F.isDeclaration()) {
        F.eraseFromParent();
      }
    }

    // Insert handler into current module
    if (Linker::linkModules(*M, std::move(handler_module))) {
      report_fatal_error("[TEASAN] Failed to link speculation handler into module");
    }
  }
}

void TeaSanPass::specHandlerCleanup(Module *M) {
  // For inline handlers: remove leftover functions
  if (Handlers[ClTeaSanHandler].is_inline == true) {
    Function *spec_handler = M->getFunction(ClTeaSanHandler);
    spec_handler->eraseFromParent();
  }
}

// A stable textual signature for a function type, used to match indirect
// call sites against address-taken functions defined in other translation
// units. This pass has no whole-program view, so a call target that isn't a
// literal Function reference (i.e. every indirect call) is otherwise
// invisible to the call-graph edges below, and finding.py's callee search
// can never reach loads/branches that only exist inside such a callback,
// regardless of how deep that search is told to go. Matching purely on the
// textual type (rather than anything TU-local) is what lets two independent
// compiles of the same function-pointer typedef agree on the same hash.
static std::string GetFunctionTypeSignature(FunctionType *FTy) {
  std::string sig;
  raw_string_ostream OS(sig);
  FTy->print(OS);
  return OS.str();
}

void TeaSanPass::visitor(Function &F, FunctionAnalysisManager &FAM) {
  LLVMContext &C = F.getContext();
  Module &M = *F.getParent();

  if (F.getName() == "main") {
    // Warm up signal gadget before main
    IRBuilder<> Builder(&*F.getEntryBlock().getFirstInsertionPt());
    FunctionCallee warmup_gadget = F.getParent()->getOrInsertFunction("teasan_signal_end",
                                                                      FunctionType::get(Type::getVoidTy(C), {})
                                                                     );
    CallInst *CI = Builder.CreateCall(warmup_gadget, {});
    this->markAsTeaSan(CI);
  }

  // Skip over teasan functions
  if (F.getName().starts_with("teasan_")) {
    return;
  }

  // Unique function name and hash
  std::string module_path = GetAbsolutePath(F.getParent()->getModuleIdentifier());
  std::string unique_name = module_path + ":" + F.getName().str();
  uint64_t func_hash = GetHash(unique_name);

  // Label this function
  uint64_t function_label = (uint32_t) func_hash << 8;
  std::string label = "__teasan_func_" + GetHexStringNoInd(function_label) + "_" + F.getName().str();

  std::string asm_snippet = "1:\n\t.set " + label + ", 1b\n";

  // - Define types
  Type *vType = Type::getVoidTy(C);
  FunctionType *functionType = FunctionType::get(vType, {vType}, false);

  // - Create inline assembly
  InlineAsm *IA = InlineAsm::get(
    functionType,
    asm_snippet,
    "",
    true
    );

  // - Insert label
  BasicBlock &Entry = F.getEntryBlock();
  IRBuilder<> Builder(&Entry, Entry.getFirstInsertionPt());
  CallInst *CI = Builder.CreateCall(IA, {});
  this->markAsTeaSan(CI);

  // Emit CallGraph assist labels
  uint32_t callerId = func_hash << 8;
  SmallSet<uint32_t, 16> seen;
  SmallSet<uint32_t, 4> seenSigs;

  // If our own address is taken anywhere in this module, some function
  // (here or in another TU) may call us through a function pointer.
  // Advertise ourselves as a candidate target for our signature so an
  // indirect call site's icall edge can be joined against us post-link.
  if (F.hasAddressTaken()) {
    uint32_t sigHash = (uint32_t) GetHash(GetFunctionTypeSignature(F.getFunctionType()));
    std::string name = formatv("__teasan_icallee_{0:X-8}_{1:X-8}", sigHash, callerId);
    auto *GV = new GlobalVariable(M, Type::getInt8Ty(C), true,
                                  GlobalValue::ExternalLinkage,
                                  ConstantInt::get(Type::getInt8Ty(C), 0), name);
    GV->setSection(".teasan_calls");
  }

  // - Get callees
  for (Instruction &I : instructions(F)) {
    Function *G = nullptr;
    uint32_t calleeId = 0x00;

    auto *CB = dyn_cast<CallBase>(&I);
    if (CB) {
      G = dyn_cast<Function>(CB->getCalledOperand()->stripPointerCasts());
    }

    // Indirect call (function pointer, not a literal callee): the concrete
    // target isn't visible from here, so record the expected signature
    // instead. Every address-taken function elsewhere with a matching
    // signature (see above) becomes a candidate callee post-link - a
    // type-based over-approximation, same idea CFI schemes use. This is a
    // best-effort widening, not a precise call graph: it can pull in
    // candidates that were never actually reachable from this call site.
    if (CB && !G && !CB->isInlineAsm()) {
      uint32_t sigHash = (uint32_t) GetHash(GetFunctionTypeSignature(CB->getFunctionType()));
      if (seenSigs.insert(sigHash).second) {
        std::string name = formatv("__teasan_icall_{0:X-8}_{1:X-8}", callerId, sigHash);
        auto *GV = new GlobalVariable(M, Type::getInt8Ty(C), true,
                                      GlobalValue::ExternalLinkage,
                                      ConstantInt::get(Type::getInt8Ty(C), 0), name);
        GV->setSection(".teasan_calls");
      }
      continue;
    }

    // skip intrinsics
    if (!G || G->isIntrinsic()) {
      continue;
    }

    module_path = GetAbsolutePath(G->getParent()->getModuleIdentifier());
    unique_name = module_path + ":" + G->getName().str();

    calleeId = GetHash(unique_name) << 8;
    if (!seen.insert(calleeId).second) {
      continue;
    }

    // - Build label from caller and callee id
    std::string name = formatv("__teasan_call_{0:X-8}_{1:X-8}", callerId, calleeId);
    auto *GV = new GlobalVariable(M, Type::getInt8Ty(C), true,
                                  GlobalValue::ExternalLinkage,
                                  ConstantInt::get(Type::getInt8Ty(C), 0), name);
    GV->setSection(".teasan_calls");
  }


  if (HasTeaSanMode("verbose")) {
    outs() << "> " << F.getName() << "\n";
  }

  // Insert canary load at beginning of every function
  // This is deal with callback functions from stdlib (overwriting reserved registers)
  this->insertCanaryLoad(C, &*F.getEntryBlock().getFirstInsertionPt());

  // Collect all CallBases, Loads and Branches
  SmallVector<LoadInst *, 16> LIS;
  SmallVector<BranchInst *, 16> BIS;
  SmallVector<CallBase *, 16> CBS;
  for (auto &BB: F) {
    for (auto &I: BB) {
      if (I.hasMetadata("teasan_metadata")) {
        continue;
      }

      if (LoadInst *LI = dyn_cast<LoadInst>(&I)) {
        LIS.push_back(LI);
      }

      if (BranchInst *BI = dyn_cast<BranchInst>(&I)) {
        if (BI->isConditional()) {
          BIS.push_back(BI);
        }
      }

      if (CallBase *CB = dyn_cast<CallBase>(&I)) {
        CBS.push_back(CB);
      }
    }
  }

  // Instrument library calls and assembly calls to restore canary afterwards
  if (ClTeaSanNoCalls.getNumOccurrences() == 0) {
    for (CallBase *CB: CBS) {
      this->instrumentCall(F, CB);
    }
  }

  // Instrument the loads of this function
  if (ClTeaSanNoLoads.getNumOccurrences() == 0) {
    size_t load_idx = 0;
    for (LoadInst *LI: LIS) {
      this->instrumentLoad(F.getParent(), LI, func_hash, &load_idx);
    }
  }

  // Instrument conditional branches to handle speculation window
  if (ClTeaSanNoBranches.getNumOccurrences() == 0) {
    size_t branch_idx = 0;
    for (BranchInst *BI : BIS) {
        this->insertSpecHandler(F.getParent(), BI, func_hash, &branch_idx);
        branch_idx++;
    }
  }
}

PreservedAnalyses TeaSanPass::run(Module &M, ModuleAnalysisManager &MAM) {
  if (!IsTeaSanEnabled()) {
    return PreservedAnalyses::all();
  }

  auto &FAM = MAM.getResult<FunctionAnalysisManagerModuleProxy>(M).getManager();

  // Set up speculation handler
  this->specHandlerSetup(&M);

  // Visit every function
  for (Function &F: M) {
    if (!F.isDeclaration()) {
      this->visitor(F, FAM);
    }
  }

  // Clean up speculation handler
  this->specHandlerCleanup(&M);

  return PreservedAnalyses::none();
}
