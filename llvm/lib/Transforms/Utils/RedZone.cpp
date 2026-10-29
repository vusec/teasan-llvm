#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/CaptureTracking.h"
#include "llvm/Analysis/Loads.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/Analysis/DomPrinter.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/MemoryBuiltins.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/RedZone.h"
#include "llvm/Transforms/Utils/TeaSan.h"
#include <map>
#include <unordered_set>
#include <assert.h>
#include <fstream>

// Adapted from FloatZone https://www.vusec.net/projects/floatzone/

using namespace llvm;

// Redzone size in bytes.
constexpr unsigned RedzoneSize = REDZONE_SIZE;
static GlobalVariable* RedzoneArray = nullptr;

// Redzone poison value array
uint32_t MAGIC_ADDR;
uint64_t REDZONE[RedzoneSize / sizeof(MAGIC_ADDR)];

// Mem family functions (to avoid calling LLVM intrinsics)
FunctionCallee FloatzoneMemmove, FloatzoneMemcpy, FloatzoneMemset;

DenseSet<AllocaInst *> getAllAllocas(Function &F) {
  DenseSet<AllocaInst *> Allocas;

  for (Instruction &I : instructions(F)) {
    if (AllocaInst *AI = dyn_cast<AllocaInst>(&I)) {
      Allocas.insert(AI);
    }
  }

  return Allocas;
}

class InterestingMemoryOperand {
public:
  Use *PtrUse;
  bool IsWrite;
  Type *OpType;
  uint64_t TypeSize;
  MaybeAlign Alignment;
  // The mask Value, if we're looking at a masked load/store.
  Value *MaybeMask;

  InterestingMemoryOperand(Instruction *I, unsigned OperandNo, bool IsWrite,
                           class Type *OpType, MaybeAlign Alignment,
                           Value *MaybeMask = nullptr)
      : IsWrite(IsWrite), OpType(OpType), Alignment(Alignment),
        MaybeMask(MaybeMask) {
    const DataLayout &DL = I->getModule()->getDataLayout();
    TypeSize = DL.getTypeStoreSizeInBits(OpType);
    PtrUse = &I->getOperandUse(OperandNo);
  }

  Instruction *getInsn() { return cast<Instruction>(PtrUse->getUser()); }

  Value *getPtr() { return PtrUse->get(); }

  void print(raw_ostream &O) {
    O << "Mem" << (IsWrite ? "Write(" : "Read(");
    O << "inst={ " << *getInsn() << " }";
    O << " size={ " << TypeSize << " }";
    O << " align=" << Alignment.valueOrOne().value();
    O << ")";
  }
  const std::string toString() {
    std::string s;
    raw_string_ostream ss(s);
    print(ss);
    return s;
  }
};


namespace {
/// Represents an Alloca with redzone instrumentation afterwards.
class InstrumentedAlloca {
  Function *F = nullptr;
  /// The instrumented alloca that has space for the redzone.
  AllocaInst *Alloca = nullptr;
  /// The element value in the array of Alloca where the redzone starts.
  Value *RedzoneStartElem = nullptr;
  /// Instructions where unpoison instrumentation was added before.
  std::vector<Instruction *> unpoisonPoints;
public:
  bool poisonedByStart = false;
  InstrumentedAlloca(Function &F, AllocaInst *A, Value *RedZoneStart, Value *ObjStart)
    : F(&F), Alloca(A), RedzoneStartElem(RedZoneStart) {
    assert(A && RedZoneStart);
  }

  AllocaInst* getAlloca(){
    return Alloca;
  }

  [[nodiscard]]
  Value* getOverflowStart(IRBuilder<>& Builder, LLVMContext &C){
    // RedzoneStartElem == old size of array in bytes
    Value *oldSize = RedzoneStartElem;
    Value* offsetToOverflow = Builder.CreateAdd(ConstantInt::get(oldSize->getType(), 16), oldSize);
    std::vector<Value *> indizes = {offsetToOverflow};
    return Builder.CreateInBoundsGEP(Alloca->getAllocatedType(), Alloca, indizes);
  }

  /// Return true if the given Value is the respective alloca.
  [[nodiscard]]
  bool isAlloca(Value *A) const {
    return Alloca == A->stripPointerCastsAndAliases();
  }

  /// Return pointer to where redzone starts.
  [[nodiscard]]
  Value *getStartOfZone(IRBuilder<>& Builder, LLVMContext &C) {
    std::vector<Value *> Indizes = {
      RedzoneStartElem,
    };
    return Builder.CreateInBoundsGEP(Alloca->getAllocatedType(), Alloca, Indizes);
  }

  /// Fills redzone with the given byte (i8) value.
  void fillRedzone(Instruction *When, bool redzone) {
    // We can only touch the alloca when it dominates our use. Otherwise
    // this violates SSA.
    DominatorTree DT(*F);
    if (!DT.dominates(Alloca, When))
      return;

    assert(When);
    LLVMContext &C = F->getContext();

    IRBuilder<> Builder(When);
    Constant *Size = ConstantInt::get(Type::getInt64Ty(C), RedzoneSize);
    Constant *Null = ConstantInt::get(Type::getInt8Ty(C), 0x0);
    Instruction *meta;

    Value *overflowStart = getOverflowStart(Builder, C);
    if(redzone) {
      // under
      meta = Builder.CreateMemCpyInline(getAlloca(), Align(16), RedzoneArray, Align(16), Size, false);
      meta->setMetadata(F->getParent()->getMDKindID("floatzone"), llvm::MDNode::get(C, llvm::ArrayRef<llvm::Metadata*>{}));
      // over
      meta = Builder.CreateMemCpyInline(overflowStart, MaybeAlign(), RedzoneArray, Align(16), Size, false);
      meta->setMetadata(F->getParent()->getMDKindID("floatzone"), llvm::MDNode::get(C, llvm::ArrayRef<llvm::Metadata*>{}));
    } else {
      // under
      meta = Builder.CreateMemSetInline(getAlloca(), Align(16), Null, Size, /*isVolatile=*/true);
      meta->setMetadata(F->getParent()->getMDKindID("floatzone"), llvm::MDNode::get(C, llvm::ArrayRef<llvm::Metadata*>{}));
      // over
      meta = Builder.CreateMemSetInline(overflowStart, MaybeAlign(), Null, Size, /*isVolatile=*/true);
      meta->setMetadata(F->getParent()->getMDKindID("floatzone"), llvm::MDNode::get(C, llvm::ArrayRef<llvm::Metadata*>{}));
    }
  }

  /// Add poison to redzone *after* the given instruction 'When'
  void poisonRedzone(Instruction *When) {
    //LLVMContext &C = F->getContext();

    // Fill redzone with magic value after the alloca.
    fillRedzone(When->getNextNode(), true);
  }

  /// Remove poison from redzone *before* instruction 'When'.
  void unpoisonRedzone(Instruction *When) {
    unpoisonPoints.push_back(When);
    //LLVMContext &C = F->getContext();

    // Clear the redzone
    fillRedzone(When, false);
  }

  /// Returns true if the alloca was already unpoisoned at Instruction 'When'.
  [[nodiscard]]
  bool alreadyUnpoisoned(Instruction *When, const DominatorTree &F) const {
    for (Instruction *I : unpoisonPoints)
      if (F.dominates(I, When))
        return true;
    return false;
  }
};
}

/// \param I The insertion point
/// \param addr The pointer the load/store is accessing
/// \param before Insert before or after the insertion point
/// \param ptrType Underlying type of the load/store access
void insertFloatzoneCheck(Instruction &I, Value &addr, bool before, Type* ptrType) {
  Function *F = I.getParent()->getParent();
  LLVMContext &C = F->getContext();
  IRBuilder<> builder(C);
  if(before){
    builder.SetInsertPoint(&I);
  }
  else{
    builder.SetInsertPoint(I.getParent(), std::next(I.getIterator()));
  }

  // The pointer we want to check
  Value* load = &addr;

  // Get the type of 'float'
  Type *floatT = llvm::Type::getFloatTy(C);
  PointerType *PtrTy = PointerType::get(C, 0);
  // Cast our original pointer to 'float *'.
  Value *floatAddr = builder.CreateBitOrPointerCast(load, PtrTy);

  // Create our magic value that we add to the loaded float.
  const fltSemantics & floatSem = floatT->getFltSemantics();
  APFloat addV(floatSem, APInt(32UL, /*magic value*/ 0x0b8b8b8aULL));
  Value *addVal = ConstantFP::get(floatT, addV);

  // Now create the actual floating point add operation (asm embedded).
  InlineAsm *IA = InlineAsm::get(FunctionType::get(llvm::Type::getVoidTy(C), {PtrTy, floatT}, false),
                                 StringRef("vaddss $0, $1, %xmm15"),
                                 StringRef("p,v,~{xmm15},~{dirflag},~{fpsr},~{flags}"),
                                 /*hasSideEffects=*/ true,
                                 /*isAlignStack*/ false,
                                 InlineAsm::AD_ATT,
                                 /*canThrow*/ false
                                 );

  std::vector<llvm::Value*> args = { floatAddr, addVal };
  builder.CreateCall(IA, args);
}

void sequentialExecuteOptimizationPostDom(Function &F, SmallVector<InterestingMemoryOperand, 16> &OperandsToInstrument,
                                          AliasAnalysis *AA) {

  auto PDT = PostDominatorTree();
  PDT.recalculate(F);
  std::map<Value *, std::set<InterestingMemoryOperand *>> AddrToInstructions;

  // pre-processing
  // group instructions that access the same address (alias considered)
  for (InterestingMemoryOperand &Operand : OperandsToInstrument) {
    if (Value *Addr = Operand.getPtr()) {

      if (AddrToInstructions.find(Addr) == AddrToInstructions.end()) {

        bool aliasFound = false;
        //handle the possibility of alias
        for (auto item : AddrToInstructions) {
          if (AA->isMustAlias(item.first, Addr)) {
            aliasFound = true;
            AddrToInstructions[item.first].insert(&Operand);
            break;
          }
        }
        //found an alias, done
        if (aliasFound) continue;

        //never appeared in the map, so add a slot
        AddrToInstructions.insert(std::pair<Value *, std::set<InterestingMemoryOperand *>>(Addr, std::set<InterestingMemoryOperand *>()));
      }
      //add the inst to the target slot (either the newly created one or an existing one)
      AddrToInstructions[Addr].insert(&Operand);
    }
  }

  std::set<Instruction *> deleted;

  for (auto item : AddrToInstructions) {
    for (auto inst1 : item.second) {
      //well, the instruction has been deleted, so who cares
      if (deleted.find(inst1->getInsn()) != deleted.end())
        continue;

      for (auto inst2 : item.second) {
        //avoid checking itself
        if (inst1->getInsn() == inst2->getInsn() || deleted.find(inst2->getInsn()) != deleted.end())
          continue;

        if (PDT.dominates(inst1->getInsn()->getParent(), inst2->getInsn()->getParent())){
          deleted.insert(inst2->getInsn());
        }
      }
    }
  }
  //Let's only keep the non-deleted ones
  SmallVector<InterestingMemoryOperand, 16> SEOTempToInstrument(OperandsToInstrument);
  OperandsToInstrument.clear();

  for (auto item: SEOTempToInstrument) {
    if (deleted.find(item.getInsn()) == deleted.end())
      OperandsToInstrument.push_back(item);
  }
}

bool isPostDominatWrapper(Instruction *InstStart, Instruction *TargetInst, llvm::PostDominatorTree &PDT) {
  BasicBlock *StartBB = InstStart->getParent();
  BasicBlock *TargetBB = TargetInst->getParent();
  if (StartBB == TargetBB) {
    for (auto &itrInst : *StartBB) {
      if (&itrInst == InstStart) {
        return false;
      }
      if (&itrInst == TargetInst) {
        return true;
      }
    }
  }
  return PDT.dominates(StartBB, TargetBB);
}

bool ConservativeCallIntrinsicCheck(Instruction *InstStart, Instruction *InstEnd, std::set<Instruction *> &callIntrinsicSet,
                                    llvm::DominatorTree &DT, llvm::PostDominatorTree &PDT) {

  for (auto TargetInst : callIntrinsicSet) {
    // InstStart -> TargetInst -> InstEnd && InstStart !PostDominat TargetInst
    if (isPotentiallyReachable(InstStart, TargetInst) && isPotentiallyReachable(TargetInst, InstEnd) && !isPostDominatWrapper(InstStart, TargetInst, PDT)) {
      return false;
    }
  }
  return true;
}

void ConservativeCallIntrinsicCollect(Function &F, std::set<Instruction *> &callIntrinsicSet) {

  for (auto &BB : F) {
    for (auto &Inst : BB) {
      // Here we check if current instruction is call instruction
      if (isa<CallInst>(&Inst)) {
        callIntrinsicSet.insert(&Inst);
        continue;
      }
      IntrinsicInst *II = dyn_cast<IntrinsicInst>(&Inst);
      // Here we check if Intrinsic ID is lifetime_end
      if (II && II->getIntrinsicID() == Intrinsic::lifetime_end) {
        callIntrinsicSet.insert(&Inst);
        continue;
      }
    }
  }
}

/// Replace all allocas in the given Function with allocas that have redzones.
static std::vector<InstrumentedAlloca> createInstrumentedAllocas(Function &F, const llvm::DenseSet<AllocaInst *> &allocas) {
  std::vector<InstrumentedAlloca> result;
  Type *Int64Ty = Type::getInt64Ty(F.getParent()->getContext());

  for (AllocaInst *A : allocas) {
    /* Rezzan code base */
    IRBuilder<> builder(A);
    Value *numElem = A->getArraySize(); // number of elements allocated
    Type *Ty = A->getAllocatedType(); // type of element allocated
    if(Ty->isEmptyTy()) continue; // [0 x i8]

    const DataLayout &DL = F.getParent()->getDataLayout();
    Value *oldSize = builder.CreateMul(numElem, builder.getInt64(DL.getTypeAllocSize(Ty))); // oldsize = numelem * sizeof(elem)
    Value *newSize = builder.CreateAdd(oldSize, builder.getInt64(RedzoneSize*2)); // +16 underflow +16 overflow
    AllocaInst *Instrumented = builder.CreateAlloca(builder.getInt8Ty(), newSize);
    Instrumented->setAlignment(Align(16));

    // %12 = getelementptr inbounds i8, i8* %11, i64 16
    std::vector<Value *> indizes = {ConstantInt::get(Int64Ty, 16)};
    Value *AllocBaseOffset = builder.CreateInBoundsGEP(Instrumented->getAllocatedType(), Instrumented, indizes);
    Value *AllocBasePtr = builder.CreateBitCast(AllocBaseOffset, A->getType()); // convert the pointer to the original pointer

    A->replaceAllUsesWith(AllocBasePtr);
    A->eraseFromParent();

    result.emplace_back(F, Instrumented, oldSize, AllocBasePtr);
  }

  return result;
}

void insertStackRedzones(Function &F, FunctionAnalysisManager &AM){
  TargetLibraryInfo &TLI = AM.getResult<TargetLibraryAnalysis>(F);
  DominatorTree DT(F);
  AssumptionCache AC(F);
  LoopInfo LI(DT);
  ScalarEvolution SE(F, TLI, AC, DT, LI);
  DenseSet<AllocaInst *> unsafe = getAllAllocas(F);

  // Add redzone to allocas
  std::vector<InstrumentedAlloca> allocas = createInstrumentedAllocas(F, unsafe);
  // Helper to find InstrumentedAlloca object for LLVM AllocaInst.
  auto getInstrumentedOrNull = [&allocas](Value *I) {
    InstrumentedAlloca* Error = nullptr;
    if (!I)
      return Error;
    I = I->stripPointerCastsAndAliases();
    I = getUnderlyingObject(I);

    for (InstrumentedAlloca &A : allocas)
      if (A.isAlloca(I))
        return &A;

    return Error;
  };

  // Additional instrumentation for lifetime starts/ends, returns, setjmp, exceptions
  // to make sure there are no old redzone remnants on the stack that would later cause false positives
  std::vector<IntrinsicInst *> starts;
  std::vector<IntrinsicInst *> ends;
  std::vector<ReturnInst *> rets;
  std::vector<CallInst *> setjmps;
  std::vector<Instruction *> throws;

  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      if (auto *II = dyn_cast<IntrinsicInst>(&I)) {
        if (II->getIntrinsicID() == Intrinsic::lifetime_end)
          ends.push_back(II);
        if (II->getIntrinsicID() == Intrinsic::lifetime_start){
          starts.push_back(II);
          }
      }

      if (auto *R = dyn_cast<ReturnInst>(&I))
        rets.push_back(R);

      if (auto *CI = dyn_cast<CallInst>(&I)){
          if(Function *Callee = CI->getCalledFunction()){
            if(Callee->getName() == "_setjmp" || Callee->getName() == "__sigsetjmp"){
              setjmps.push_back(CI);
            }
          }
      }
      else if (auto *LP = dyn_cast<LandingPadInst>(&I)) {
          throws.push_back(LP);
      }
    }
  }

  // Poison the respective alloca after each lifetime start.
  for (Instruction *I : starts) {
    if (InstrumentedAlloca *A = getInstrumentedOrNull(I->getOperand(1))){
      A->poisonRedzone(/*When=*/I);
      A->poisonedByStart = true;
      }
  }

  // Unpoison the respective alloca after each lifetime end.
  for (Instruction *I : ends) {
    if (InstrumentedAlloca *A = getInstrumentedOrNull(I->getOperand(1)))
      A->unpoisonRedzone(/*When=*/I);
  }

  // Some allocas will not have life time markers. Let's poison them right after
  // the alloca instruction
  for(InstrumentedAlloca &A : allocas){
    if(!A.poisonedByStart){
      bool dominatesAllRets = true;
      DominatorTree DT(F);
      for(ReturnInst *ret : rets) {
        if (!DT.dominates(A.getAlloca(), ret)) {
          // We have found an Alloca that does not dominates all rets.
          // TODO for the time being we do not instrument this corner case
          dominatesAllRets = false;
          break;
        }
      }
      if(dominatesAllRets) {
        A.poisonRedzone(A.getAlloca());
      }
    }
  }

  DominatorTree domTree(F);

  // Check every return if there is an alloca that hasn't been unpoisoned
  // because of a previous lifetime.end.
  for (Instruction *Ret : rets) {
    for (InstrumentedAlloca &A : allocas) {
      // Check if a previous unpoison already happened.
      // E.g.:
      //   lifetime.end(alloca) <- poison removed here
      //   ret <- no need to poison again here
      if (A.alreadyUnpoisoned(Ret, domTree))
        continue;

      A.unpoisonRedzone(/*When=*/Ret);
    }
  }

  // %1 = tail call i64 asm "mov %rsp, $0 ", "=r,~{dirflag},~{fpsr},~{flags}"() #2, !srcloc !5
  const std::string &getRSP = "mov %rsp, $0 ";
  const std::string &getRSPConstraints = "=r,~{dirflag},~{fpsr},~{flags}";

  // Check every setjmp/exception landing pad: call restore stack func
  LLVMContext &C = F.getContext();
  Module *M = F.getParent();
  FunctionType* clearStackTy = FunctionType::get(Type::getVoidTy(C), {Type::getInt64Ty(C)}, false);
  FunctionCallee clearStack = M->getOrInsertFunction("clear_stack_on_jump", clearStackTy);
  auto *f = dyn_cast_or_null<Function>(clearStack.getCallee());
  f->setLinkage(GlobalValue::ExternalWeakLinkage);
  f->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
  for (CallInst* jmp : setjmps) {
    // insert after jmp: call
    // check if return value of setjmp is nonzero (otherwise its the setting of env)
    IRBuilder<> builder(jmp->getNextNode());
    Value* cmp = builder.CreateICmp(CmpInst::Predicate::ICMP_NE, jmp, ConstantInt::getNullValue(Type::getInt32Ty(C)));
    Instruction* split = &*std::next(cast<Instruction>(cmp)->getIterator());

    // insert the call to clear stack only if the cmp result is true (i.e. setjmp != 0)
    // where != 0 implies the setjmp comes from a longjmp
    Instruction *endOfThen = SplitBlockAndInsertIfThen(cmp, split, /*unreachable*/false);
    builder.SetInsertPoint(endOfThen);

    // get RSP
    FunctionType* getRegAsmFuncTy = FunctionType::get(Type::getInt64Ty(C), {}, false);
    InlineAsm *getRSPAsm = InlineAsm::get(getRegAsmFuncTy, getRSP, getRSPConstraints, false);
    Value *rsp = builder.CreateCall(getRSPAsm, {}, "getRSPAsm");

    builder.CreateCall(clearStack, {rsp});
  }

  for (Instruction* t : throws) {
    IRBuilder<> builder(t->getNextNode());

    FunctionType* getRegAsmFuncTy = FunctionType::get(Type::getInt64Ty(C), {}, false);
    InlineAsm *getRSPAsm = InlineAsm::get(getRegAsmFuncTy, getRSP, getRSPConstraints, false);
    Value *rsp = builder.CreateCall(getRSPAsm, {}, "getRSPAsm");

    builder.CreateCall(clearStack, {rsp});
  }
}

void getInterestingMemoryOperands(Instruction &I, SmallVectorImpl<InterestingMemoryOperand> &Interesting) {

  if (I.hasMetadata("nosanitize")) {
    return;
  }

  if (LoadInst *LI = dyn_cast<LoadInst>(&I)) {
    Interesting.emplace_back(&I, LI->getPointerOperandIndex(), false,
                                      LI->getType(), LI->getAlign());
  }
  if (StoreInst *SI = dyn_cast<StoreInst>(&I)) {
    Interesting.emplace_back(&I, SI->getPointerOperandIndex(), true,
                                      SI->getValueOperand()->getType(), SI->getAlign());
  }
  //TODO Missing atomic mem operations: AtomicRMWInst, AtomicCmpXchgInst, llvm.masked.load, llvm.masked.store
}

// Entry point of our implementation. This is executed on every function F.
void RedZonePass::runOnFunc(Function &F, FunctionAnalysisManager &AM) {
  //Collect all the analysis we can
  TargetLibraryInfo &TLI = AM.getResult<TargetLibraryAnalysis>(F);
  DominatorTree DT(F);
  AssumptionCache AC(F);
  LoopInfo LI(DT);
  ScalarEvolution SE(F, TLI, AC, DT, LI);
  const DataLayout &DL = F.getParent()->getDataLayout();
  ObjectSizeOpts ObjSizeOpts;
  ObjSizeOpts.RoundToAlign = true;
  ObjectSizeOffsetVisitor ObjSizeVis(DL, &TLI, F.getContext(), ObjSizeOpts);

  // Instrument stack variables with redzones
  // TODO: Add switch to enable/disable stack
  if (!HasTeaSanMode("nostack")) {
    insertStackRedzones(F, AM);
  }

  // Run some optimization passes to simplify instrumentation: only if not -O0
  if(!F.hasOptNone()){
    AM.clear();
    InstCombinePass().run(F, AM);
    AM.clear();
    SimplifyCFGPass().run(F, AM);
  }

  return;
}

void createGlobalRedzoneArray(Module &M)
{
  LLVMContext &CTX = M.getContext();
  StringRef magicStr = StringRef((const char*)REDZONE, RedzoneSize);
  llvm::Constant *floatarray = llvm::ConstantDataArray::getString(CTX, magicStr, false);

  // insert the global redzone value
  RedzoneArray = dyn_cast_or_null<GlobalVariable>(
      M.getOrInsertGlobal("__teasan_magic", floatarray->getType())
  );

  RedzoneArray->setLinkage(GlobalValue::PrivateLinkage);
  RedzoneArray->setAlignment(Align(16));
  RedzoneArray->setConstant(true);
  RedzoneArray->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
  RedzoneArray->setInitializer(floatarray);
}

Type * wrapGlobalPackedType(GlobalVariable *G)
{
  LLVMContext &CTX = G->getContext();
  Type* Int8Ty = Type::getInt8Ty(CTX);
  Type* GlobalRedzoneTy = ArrayType::get(Int8Ty, RedzoneSize);

  // Retrieve the allocated type
  Type *Ty = G->getValueType();
  if (!Ty) return nullptr;

  // Create a new literal unpacked struct with the original type at index 0,
  // and the redzone at index 1 (offset size of original type)
  StructType *wrappedTy = StructType::get(CTX, {GlobalRedzoneTy, Ty, GlobalRedzoneTy}, false);
  assert(wrappedTy);

  return wrappedTy;
}

void insertGlobalsRedzones(Module &M){
  LLVMContext &CTX = M.getContext();
  Type* Int32Ty = Type::getInt32Ty(CTX);
  Type* Int1Ty = Type::getInt1Ty(CTX);
  Type* Int8Ty = Type::getInt8Ty(CTX);
  Type* Int16Ty = Type::getInt16Ty(CTX);

  // Get initialiser for redzone
  Constant *Val = ConstantInt::get(Int32Ty, MAGIC_ADDR, false);
  std::vector<Constant *> psn(RedzoneSize / sizeof(MAGIC_ADDR), Val);
  Constant *redInit = ConstantArray::get(ArrayType::get(Int32Ty, RedzoneSize / sizeof(MAGIC_ADDR)), psn);

  Constant *zero = ConstantInt::get(Type::getInt32Ty(M.getContext()), 0, false);
  Constant *one = ConstantInt::get(Type::getInt32Ty(M.getContext()), 1, false);
  Constant *indices[] = {zero, one};

  // Create a quick list so that we're not modifying the list we're iterating over
  std::unordered_set<GlobalVariable*> globals;

  for (GlobalVariable &G : M.globals()) {
      // Double check these aren't functions but variables
      if (isa<Function>(G)) continue;
      if (isa<GlobalIFunc>(G)) continue;

      // Make sure this global has a form of an initialiser and isn't a declaration
      if (!(G.hasInitializer())) continue;
      if (G.isExternallyInitialized()) continue;

      // Check again that this global isn't a declaration or other weird global
      if (G.isDeclaration()) continue;
      if (G.isDeclarationForLinker()) continue;
      if (G.hasSection()) continue;

      // Ignore 0.125, 1 and 2 byte globals since we do not sanitize them at the moment
      if (G.getValueType() == Int1Ty)  continue;
      if (G.getValueType() == Int8Ty)  continue;
      if (G.getValueType() == Int16Ty) continue;

      // Skip builtins
      if (G.hasName()) {
          if (G.getName().starts_with(".llvm")) {
              continue;
          }
      }

      // TODO: Check validity hereof
      // Check if the types are valid
      Type *valTy = dyn_cast<Type>(G.getValueType());
      Type *ptrTy = dyn_cast<PointerType>(G.getType());
      if ((!valTy) || (!ptrTy)) continue;
      if (!(valTy->isSized())) continue;

      // We only want to wrap global variables local to this module
      switch(G.getLinkage()) {
          case GlobalValue::ExternalLinkage:
          case GlobalValue::InternalLinkage:
          case GlobalValue::PrivateLinkage:
          case GlobalValue::WeakAnyLinkage:
          case GlobalValue::WeakODRLinkage:
          {
              globals.insert(&G);
              break;
          }
          default:
          {
              break;
          }
      }
  }

  // For each global in the list we stored, wrap it in a new type with a redzone appended
  std::unordered_set<GlobalVariable *> deleted;

  for (auto *G : globals) {
      if (!G) continue;

      // Create a new name based on the old name
      StringRef gName = (G->hasName()) ? (G->getName()) : StringRef("");
      std::string newName = (gName.str()).append(".wrapped");

      // Get the original types (type of G is always a pointer but need it for casting later)
      //Type *origTy = dyn_cast<Type>(G->getValueType());
      PointerType *origTyPtr = dyn_cast<PointerType>(G->getType());
      assert(origTyPtr);

      // See if a wrapper exists for this type and otherwise make one
      Type *wrapperTy = wrapGlobalPackedType(G);
      if (!wrapperTy) {
          globals.erase(G);
          continue;
      }

      // Sanity checks
      assert(wrapperTy);
      assert(dyn_cast<StructType>(wrapperTy));
      assert(wrapperTy->getNumContainedTypes() == 2);
      //assert(wrapperTy->getContainedType(0) == origTy);

      // Get original initialiser
      Constant *origInit = G->getInitializer();
      assert(origInit);

      // Create a constant struct that initialises the original allocation to its original
      // initialiser and sets the redzone to zeros.
      Constant *wrapInit = ConstantStruct::get(
            dyn_cast<StructType>(wrapperTy), {
                redInit, origInit, redInit
            }
        );

      GlobalVariable *newG = new GlobalVariable(
          M, wrapperTy, G->isConstant(), G->getLinkage(),
          wrapInit, newName,
          G, G->getThreadLocalMode(),
          origTyPtr->getAddressSpace()
      ); assert(newG);

      // Copy some metadata and other information explicitly
      newG->copyAttributesFrom(G);
      newG->copyMetadata(G, 0);
      newG->setAlignment(MaybeAlign());

      // Sanity checks
      assert(newG->getValueType());
      assert(newG->getValueType() == wrapperTy);
      assert(newG->getValueType()->getNumContainedTypes() == 2);
      //assert(newG->getValueType()->getContainedType(0) == origTy);

      // Create a pointer (of the correct type) to the original object
      Constant *origGlobalPtr = ConstantExpr::getInBoundsGetElementPtr(
          wrapperTy, newG, indices
      ); assert(origGlobalPtr);

      // Replace all uses in the module with the pointer to the zeroth index of the new global
      G->replaceAllUsesWith(origGlobalPtr);

      // For external references to this global, also modify their references to the new global
      switch (G->getLinkage())
      {
          case llvm::GlobalValue::ExternalLinkage:
          case llvm::GlobalValue::WeakAnyLinkage:
          case llvm::GlobalValue::WeakODRLinkage:
          {
              // Update name to the new global
              std::string Asm(".globl ");
              Asm += G->getName();
              Asm += '\n';
              Asm += ".set ";
              Asm += G->getName();
              Asm += ", ";
              Asm += newG->getName();
              Asm += " + " + std::to_string(RedzoneSize);
              M.appendModuleInlineAsm(Asm);
              break;
          }
          default:
              break;
      }

      // Mark this global as should-be-deleted
      deleted.insert(G);
  }

  // Delete separately to avoid causing issues with iterating over the list you're modifying
  for (auto *G : globals) {
      if (!G)
          continue;
      G->eraseFromParent();
  }
}

PreservedAnalyses RedZonePass::run(Module &M, ModuleAnalysisManager &MAM){
  if (!IsTeaSanEnabled()) {
    return PreservedAnalyses::all();
  }

  // Prepare redzone values
  MAGIC_ADDR = GetTeaSanMagic();
  for (size_t idx = 0; idx < (RedzoneSize / sizeof(MAGIC_ADDR)); idx++) {
    REDZONE[idx] = ((uint64_t) MAGIC_ADDR << 32) | (uint64_t) MAGIC_ADDR;
  }

  auto &FAM = MAM.getResult<FunctionAnalysisManagerModuleProxy>(M).getManager();

  // Instrument global variables with redzones
  insertGlobalsRedzones(M);

  // Create global redzone array (used for setting redzone bytes)
  createGlobalRedzoneArray(M);

  for (Function &F : M){
    if (!F.isDeclaration() && !F.hasFnAttribute(llvm::Attribute::DisableSanitizerInstrumentation)){
      runOnFunc(F, FAM);
    }
  }

  return PreservedAnalyses::none();
}

