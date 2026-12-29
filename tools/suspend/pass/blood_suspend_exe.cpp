// blood-suspend for plain executables: forked tasks become state machines.
//
// A link-time pass, loaded by lld at full LTO:
//   * waits are recv, send, poll and the park inside std.tasks' CancelToken.wait_timeout (sleep);
//   * the root is a fork: std.rt.pool_fork asks `sm_starter` whether the job's code has a resumable
//     body, and if so hands it to the run loop instead of the pool.
// The original bodies stay for blocking callers (main, the runtime).
//
// The run loop is runtime/smloop.blood, written in Blood: this pass fills its stubs and calls its wait
// functions. The pass also still carries its side of an earlier comparison loop written in C (the
// "C first proof", `smrt_*` and `blood_sm_*` below), used only when smloop.blood is not in the module.
// That C loop is not part of this repository.
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/IR/AttributeMask.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
// LLVM 22 moved the plugin header.
#if __has_include("llvm/Plugins/PassPlugin.h")
#include "llvm/Plugins/PassPlugin.h"
#else
#include "llvm/Passes/PassPlugin.h"
#endif
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Coroutines/CoroCleanup.h"
#include "llvm/Transforms/Coroutines/CoroEarly.h"
#include "llvm/Transforms/Coroutines/CoroSplit.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include <cstdlib>

using namespace llvm;

namespace {

enum class Wait { None, Recv, Send, Poll, Park };

// The runtime's own waits are lock back-off and thread parking: they keep the thread.
bool isRuntime(const Function &F) {
  StringRef N = F.getName();
  return N.contains("$std.rt.") || N.contains("$std.sync.") || N.starts_with("__blood_") ||
         N.starts_with("blood_rt_");
}

// Code whose calls through pointers are left alone: fibers and the runtime's C-like parts run on
// stacks and threads this pass cannot suspend. std.sync's wrappers (`with_mutex` and friends) do
// call the app's closures, so they may join.
bool isOpaque(const Function &F) {
  StringRef N = F.getName();
  return N.contains("$std.rt.") || N.starts_with("__blood_") || N.starts_with("blood_rt_");
}

using Shape = std::pair<FunctionType *, unsigned>; // type and calling convention

void say(const Twine &Line) {
  errs() << Line << "\n";
  if (const char *Path = std::getenv("SUSPEND_LOG")) {
    std::error_code Failed;
    raw_fd_ostream Out(Path, Failed, sys::fs::OF_Append);
    if (!Failed)
      Out << Line << "\n";
  }
}

Shape shapeOf(const Function &F) { return {F.getFunctionType(), F.getCallingConv()}; }

bool isIndirect(const CallInst &C) { return !C.getCalledFunction() && !C.isInlineAsm() && C.isIndirectCall(); }

bool usedAsValue(const Function &F) {
  for (const Use &U : F.uses()) {
    auto *C = dyn_cast<CallBase>(U.getUser());
    if (!C || !C->isCallee(&U))
      return true;
  }
  return false;
}

Wait waitOf(const CallBase &C) {
  const Function *G = C.getCalledFunction();
  if (!G)
    return Wait::None;
  StringRef N = G->getName();
  // std.tasks.sleep ends here: it parks its thread on a futex word. By link time sleep and
  // CancelToken.wait_timeout are inlined into their caller, so any park outside the runtime counts.
  if (N.starts_with("blood$std.rt.park_point$") && !isRuntime(*C.getFunction()))
    return Wait::Park;
  if (!G->isDeclaration())
    return Wait::None;
  if (N == "recv")
    return Wait::Recv;
  if (N == "send")
    return Wait::Send;
  if (N == "poll")
    return Wait::Poll;
  return Wait::None;
}

struct Builder {
  Module &M;
  LLVMContext &Cx;
  Type *Ptr, *I1, *I8, *I32, *I64, *Void;
  DenseMap<Function *, Function *> Clone;
  // The candidates a call through a pointer of this shape is compared with, and the picker.
  MapVector<Shape, SmallVector<Function *, 8>> Values;
  DenseMap<Shape, Function *> Picker;
  bool Trace = std::getenv("SUSPEND_TRACE") != nullptr;
  unsigned Sites = 0;

  bool BloodLoop = false; // std/rt/smloop.blood is in the module

  Builder(Module &M)
      : M(M), Cx(M.getContext()), Ptr(PointerType::get(Cx, 0)), I1(Type::getInt1Ty(Cx)),
        I8(Type::getInt8Ty(Cx)), I32(Type::getInt32Ty(Cx)), I64(Type::getInt64Ty(Cx)),
        Void(Type::getVoidTy(Cx)) {}

  // A host entry point: weak, so a library also links and loads where no such host exists.
  FunctionCallee host(StringRef Name, Type *Ret, ArrayRef<Type *> Args) {
    FunctionCallee C = M.getOrInsertFunction(Name, FunctionType::get(Ret, Args, false));
    cast<Function>(C.getCallee())->setLinkage(GlobalValue::ExternalWeakLinkage);
    return C;
  }

  Value *intrinsic(IRBuilder<> &B, Intrinsic::ID ID, ArrayRef<Value *> Args, ArrayRef<Type *> Tys = {}) {
    return B.CreateCall(Intrinsic::getOrInsertDeclaration(&M, ID, Tys), Args);
  }

  // Trace builds only: blood_sm_trace(kind, name) where the builder is.
  void note(IRBuilder<> &B, StringRef Kind, StringRef Name) {
    if (!Trace)
      return;
    B.CreateCall(host("blood_sm_trace", Void, {Ptr, Ptr}),
                 {B.CreateGlobalString(Kind, "sm.kind", 0, &M), B.CreateGlobalString(Name, "sm.name", 0, &M)});
  }

  // blood_sm_pick.N(p): the `.sm` body of the function at p, or null.
  void picker(Shape S, ArrayRef<Function *> Candidates) {
    Function *P = Function::Create(FunctionType::get(Ptr, {Ptr}, false), GlobalValue::InternalLinkage,
                                   "blood_sm_pick." + Twine(Picker.size()), &M);
    Picker[S] = P;
    IRBuilder<> B(BasicBlock::Create(Cx, "entry", P));
    for (Function *F : Candidates) {
      BasicBlock *Hit = BasicBlock::Create(Cx, "hit", P);
      BasicBlock *Next = BasicBlock::Create(Cx, "next", P);
      B.CreateCondBr(B.CreateICmpEQ(P->getArg(0), F), Hit, Next);
      B.SetInsertPoint(Hit);
      B.CreateRet(Clone[F]);
      B.SetInsertPoint(Next);
    }
    B.CreateRet(ConstantPointerNull::get(cast<PointerType>(Ptr)));
  }

  struct Frame {
    Function *F;
    Value *Handle;
    BasicBlock *Cleanup, *Suspend;
  };

  // Suspends at the builder's point (in an open block); execution continues in the returned block.
  BasicBlock *suspend(IRBuilder<> &B, Frame &Fr) {
    Value *S = intrinsic(B, Intrinsic::coro_suspend, {ConstantTokenNone::get(Cx), B.getFalse()});
    BasicBlock *Resume = BasicBlock::Create(Cx, "sm.resume", Fr.F);
    SwitchInst *Sw = B.CreateSwitch(S, Fr.Suspend, 2);
    Sw->addCase(B.getInt8(0), Resume);
    Sw->addCase(B.getInt8(1), Fr.Cleanup);
    B.SetInsertPoint(Resume);
    return Resume;
  }

  // Splits before `At` and leaves the builder in the now open first half.
  BasicBlock *splitOpen(IRBuilder<> &B, Instruction *At) {
    BasicBlock *Head = At->getParent();
    BasicBlock *Tail = Head->splitBasicBlock(At, "sm.cont");
    Head->getTerminator()->eraseFromParent();
    B.SetInsertPoint(Head);
    return Tail;
  }

  // "would this block?", asked of whichever loop is there.
  Value *ask(IRBuilder<> &B, StringRef What, ArrayRef<Value *> Args) {
    if (BloodLoop)
      return call(B, blood(("blood$std.rt.sm_wait_" + What + "$").str()), Args);
    SmallVector<Type *, 3> Types;
    for (Value *V : Args)
      Types.push_back(V->getType());
    return B.CreateCall(host(("smrt_wait_" + What).str(), I1, Types), Args);
  }

  // call @wait(...)  ->  if (smrt_wait_*(...)) suspend; then the call, which no longer blocks.
  void rewriteWait(Frame &Fr, CallInst *C, Wait W) {
    IRBuilder<> B(Cx);
    BasicBlock *Tail = splitOpen(B, C);
    Value *Would = nullptr;
    auto A = [&](unsigned I) { return C->getArgOperand(I); };
    auto wide = [&](Value *V) { return B.CreateSExtOrTrunc(V, I64); };
    switch (W) {
    case Wait::Recv:
    case Wait::Send:
      Would = ask(B, "io", {wide(A(0)), B.getInt64(W == Wait::Send)});
      break;
    case Wait::Poll:
      Would = ask(B, "poll", {BloodLoop ? B.CreatePtrToInt(A(0), I64) : A(0), wide(A(1)), wide(A(2))});
      break;
    case Wait::Park: // (word, expected, &Option<u64> timeout): true only for a timed park that would wait
      Would = ask(B, "park", {A(0), A(1), A(2)});
      break;
    case Wait::None:
      llvm_unreachable("not a wait");
    }
    BasicBlock *Susp = BasicBlock::Create(Cx, "sm.wait", Fr.F);
    // A sleep that was slept here skips the park; every other wait goes on to its call.
    BasicBlock *After = Tail;
    if (W == Wait::Park) {
      After = Tail->splitBasicBlock(C->getNextNode(), "sm.parked");
      if (!C->use_empty())
        report_fatal_error("blood-suspend: the result of park_point is used");
    }
    B.CreateCondBr(Would, Susp, Tail);
    B.SetInsertPoint(Susp);
    note(B, "wait-pause", Fr.F->getName());
    suspend(B, Fr);
    note(B, "wait-resume", Fr.F->getName());
    B.CreateBr(After);

    if (W == Wait::Poll)
      C->setArgOperand(2, ConstantInt::get(A(2)->getType(), 0));
  }

  // h = child(..., &r); while (!done(h)) { suspend; resume(h); } destroy(h); leaves the builder
  // after it and returns r (null for void).
  Value *drive(IRBuilder<> &B, Frame &Fr, FunctionCallee Child, CallInst *C) {
    Type *RetTy = C->getType();
    IRBuilder<> Entry(&Fr.F->getEntryBlock(), Fr.F->getEntryBlock().getFirstInsertionPt());
    AllocaInst *Slot = RetTy->isVoidTy() ? nullptr : Entry.CreateAlloca(RetTy, nullptr, "sm.ret");
    SmallVector<Value *, 8> Args(C->args());
    if (Slot)
      Args.push_back(Slot);
    CallInst *H = B.CreateCall(Child, Args);
    H->setCallingConv(C->getCallingConv());
    // What the call site says about how an argument is passed holds for the pausable body too.
    for (unsigned I = 0; I < C->arg_size(); I++)
      for (Attribute::AttrKind K : {Attribute::ByVal, Attribute::ZExt, Attribute::SExt, Attribute::InReg})
        if (Attribute A = C->getAttributes().getParamAttr(I, K); A.isValid())
          H->addParamAttr(I, A);

    BasicBlock *Check = BasicBlock::Create(Cx, "sm.check", Fr.F);
    BasicBlock *Pending = BasicBlock::Create(Cx, "sm.pending", Fr.F);
    BasicBlock *Done = BasicBlock::Create(Cx, "sm.done", Fr.F);
    BasicBlock *Drop = BasicBlock::Create(Cx, "sm.drop", Fr.F);
    B.CreateBr(Check);
    B.SetInsertPoint(Check);
    B.CreateCondBr(intrinsic(B, Intrinsic::coro_done, {H}), Done, Pending);

    B.SetInsertPoint(Pending);
    Value *S = intrinsic(B, Intrinsic::coro_suspend, {ConstantTokenNone::get(Cx), B.getFalse()});
    BasicBlock *Again = BasicBlock::Create(Cx, "sm.again", Fr.F);
    SwitchInst *Sw = B.CreateSwitch(S, Fr.Suspend, 2);
    Sw->addCase(B.getInt8(0), Again);
    Sw->addCase(B.getInt8(1), Drop);
    B.SetInsertPoint(Again);
    intrinsic(B, Intrinsic::coro_resume, {H});
    B.CreateBr(Check);

    B.SetInsertPoint(Drop); // destroyed while the child was suspended
    intrinsic(B, Intrinsic::coro_destroy, {H});
    B.CreateBr(Fr.Cleanup);

    B.SetInsertPoint(Done);
    intrinsic(B, Intrinsic::coro_destroy, {H});
    return Slot ? B.CreateLoad(RetTy, Slot) : nullptr;
  }

  void rewriteCall(Frame &Fr, CallInst *C, Function *Callee) {
    IRBuilder<> B(Cx);
    BasicBlock *Tail = splitOpen(B, C);
    Value *R = drive(B, Fr, Clone.lookup(Callee), C);
    B.CreateBr(Tail);
    if (R)
      C->replaceAllUsesWith(R);
    C->eraseFromParent();
  }

  // r = call %p(...)  ->  s = pick(p); r = s ? drive(s, ...) : p(...)
  void rewriteIndirect(Frame &Fr, CallInst *C) {
    Shape S{C->getFunctionType(), C->getCallingConv()};
    Function *Pick = Picker.lookup(S);
    Sites++;
    IRBuilder<> B(Cx);
    BasicBlock *Tail = splitOpen(B, C);
    Value *Target = B.CreateCall(Pick, {C->getCalledOperand()});
    BasicBlock *Plain = BasicBlock::Create(Cx, "sm.plain", Fr.F);
    BasicBlock *Driven = BasicBlock::Create(Cx, "sm.indirect", Fr.F);
    B.CreateCondBr(B.CreateIsNull(Target), Plain, Driven);

    B.SetInsertPoint(Plain);
    CallInst *Same = cast<CallInst>(C->clone());
    B.Insert(Same);
    B.CreateBr(Tail);

    B.SetInsertPoint(Driven);
    SmallVector<Type *, 8> Params(S.first->params());
    if (!C->getType()->isVoidTy())
      Params.push_back(Ptr);
    note(B, "indirect-enter", Fr.F->getName());
    Value *R = drive(B, Fr, FunctionCallee(FunctionType::get(Ptr, Params, false), Target), C);
    note(B, "indirect-leave", Fr.F->getName());
    BasicBlock *From = B.GetInsertBlock();
    B.CreateBr(Tail);

    if (R) {
      B.SetInsertPoint(Tail, Tail->begin());
      PHINode *Both = B.CreatePHI(C->getType(), 2);
      C->replaceAllUsesWith(Both);
      Both->addIncoming(Same, Plain);
      Both->addIncoming(R, From);
    }
    C->eraseFromParent();
  }

  // The declaration of f.sm: f's parameters, then where to put the result; returns the handle.
  void declare(Function *F) {
    SmallVector<Type *, 8> Params(F->getFunctionType()->params());
    if (!F->getReturnType()->isVoidTy())
      Params.push_back(Ptr);
    Function *N = Function::Create(FunctionType::get(Ptr, Params, false), GlobalValue::InternalLinkage,
                                   F->getName() + ".sm", &M);
    N->setCallingConv(F->getCallingConv());
    Clone[F] = N;
  }

  void define(Function *F, const SetVector<Function *> &Set) {
    Function *N = Clone[F];
    ValueToValueMapTy VMap;
    auto It = N->arg_begin();
    for (Argument &A : F->args()) {
      It->setName(A.getName());
      VMap[&A] = &*It++;
    }
    SmallVector<ReturnInst *, 8> Rets;
    CloneFunctionInto(N, F, VMap, CloneFunctionChangeType::LocalChangesOnly, Rets);
    stripDebugInfo(*N);

    // The parameters outlive the first call now: they are kept in the coroutine's frame.
#if LLVM_VERSION_MAJOR >= 21
    const Attribute::AttrKind NotKept = Attribute::Captures;
#else
    const Attribute::AttrKind NotKept = Attribute::NoCapture;
#endif
    for (unsigned I = 0; I < N->arg_size(); I++)
      for (Attribute::AttrKind K : {NotKept, Attribute::NoAlias, Attribute::ReadOnly, Attribute::WriteOnly,
                                    Attribute::ReadNone, Attribute::Returned, Attribute::StructRet,
                                    Attribute::Initializes, Attribute::DeadOnUnwind, Attribute::Writable})
        N->removeParamAttr(I, K);
    N->removeRetAttrs(AttributeFuncs::typeIncompatible(N->getReturnType(), N->getAttributes().getRetAttrs()));
    for (Attribute::AttrKind K : {Attribute::Memory, Attribute::WillReturn, Attribute::MustProgress, Attribute::NoRecurse,
                                  Attribute::NoFree, Attribute::NoSync, Attribute::AlwaysInline, Attribute::InlineHint})
      N->removeFnAttr(K);
    N->addFnAttr(Attribute::PresplitCoroutine);
    N->setComdat(nullptr);
    N->setSection("");

    BasicBlock *Body = &N->getEntryBlock();
    BasicBlock *Entry = BasicBlock::Create(Cx, "sm.entry", N, Body);
    BasicBlock *Alloc = BasicBlock::Create(Cx, "sm.alloc", N, Body);
    BasicBlock *Begin = BasicBlock::Create(Cx, "sm.begin", N, Body);
    BasicBlock *Final = BasicBlock::Create(Cx, "sm.final", N);
    BasicBlock *Cleanup = BasicBlock::Create(Cx, "sm.cleanup", N);
    BasicBlock *Suspend = BasicBlock::Create(Cx, "sm.suspend", N);
    IRBuilder<> B(Entry);
    Value *Null = ConstantPointerNull::get(cast<PointerType>(Ptr));
    Value *Id = intrinsic(B, Intrinsic::coro_id, {B.getInt32(16), Null, Null, Null});
    B.CreateCondBr(intrinsic(B, Intrinsic::coro_alloc, {Id}), Alloc, Begin);
    B.SetInsertPoint(Alloc);
    Value *Size = intrinsic(B, Intrinsic::coro_size, {}, {I64});
    // What the body keeps across a wait may be vectors, which need more than malloc's alignment.
    Value *Align = intrinsic(B, Intrinsic::coro_align, {}, {I64});
    Value *Up = B.CreateAnd(B.CreateAdd(Size, B.CreateSub(Align, B.getInt64(1))), B.CreateNeg(Align));
    Value *Mem = B.CreateCall(M.getOrInsertFunction("aligned_alloc", FunctionType::get(Ptr, {I64, I64}, false)),
                              {Align, Up});
    B.CreateBr(Begin);
    B.SetInsertPoint(Begin);
    PHINode *Buf = B.CreatePHI(Ptr, 2);
    Buf->addIncoming(Null, Entry);
    Buf->addIncoming(Mem, Alloc);
    Value *Handle = intrinsic(B, Intrinsic::coro_begin, {Id, Buf});
    BranchInst *ToBody = B.CreateBr(Body);
    // Fixed allocas belong to the new entry block, or they become dynamic ones.
    for (Instruction &I : make_early_inc_range(*Body))
      if (auto *A = dyn_cast<AllocaInst>(&I))
        if (isa<ConstantInt>(A->getArraySize()))
          A->moveBefore(Entry->getTerminator()->getIterator());
    (void)ToBody;

    Frame Fr{N, Handle, Cleanup, Suspend};

    B.SetInsertPoint(Final);
    Value *S = intrinsic(B, Intrinsic::coro_suspend, {ConstantTokenNone::get(Cx), B.getTrue()});
    BasicBlock *Trap = BasicBlock::Create(Cx, "sm.resumed_after_end", N);
    SwitchInst *Sw = B.CreateSwitch(S, Suspend, 2);
    Sw->addCase(B.getInt8(0), Trap);
    Sw->addCase(B.getInt8(1), Cleanup);
    B.SetInsertPoint(Trap);
    B.CreateUnreachable();
    B.SetInsertPoint(Cleanup);
    Value *Old = intrinsic(B, Intrinsic::coro_free, {Id, Handle});
    B.CreateCall(M.getOrInsertFunction("free", FunctionType::get(Void, {Ptr}, false)), {Old});
    B.CreateBr(Suspend);
    B.SetInsertPoint(Suspend);
    intrinsic(B, Intrinsic::coro_end, {Handle, B.getFalse(), ConstantTokenNone::get(Cx)});
    B.CreateRet(Handle);

    for (ReturnInst *R : Rets) {
      B.SetInsertPoint(R);
      if (Value *V = R->getReturnValue())
        B.CreateStore(V, N->getArg(N->arg_size() - 1));
      B.CreateBr(Final);
      R->eraseFromParent();
    }

    SmallVector<std::pair<CallInst *, Function *>, 16> Calls;
    SmallVector<CallInst *, 8> Through;
    SmallVector<std::pair<CallInst *, Wait>, 4> Waits;
    for (Instruction &I : instructions(*N))
      if (auto *C = dyn_cast<CallInst>(&I)) {
        C->setTailCallKind(CallInst::TCK_None);
        // The runtime's own waits keep the thread, also in a wrapper that joined the set.
        if (Wait W = waitOf(*C); W != Wait::None && !isRuntime(*F))
          Waits.push_back({C, W});
        else if (Function *G = C->getCalledFunction(); G && Set.contains(G))
          Calls.push_back({C, G});
        else if (isIndirect(*C) && Picker.count({C->getFunctionType(), C->getCallingConv()}))
          Through.push_back(C);
      }
    for (auto &[C, W] : Waits)
      rewriteWait(Fr, C, W);
    for (auto &[C, G] : Calls)
      rewriteCall(Fr, C, G);
    for (CallInst *C : Through)
      rewriteIndirect(Fr, C);
    if (Trace) {
      IRBuilder<> T(Body, Body->getFirstInsertionPt());
      note(T, "sm-enter", F->getName());
      T.SetInsertPoint(Final, Final->begin());
      note(T, "sm-leave", F->getName());
      // A call of the original body of a function that is used as a value holds the worker.
      if (usedAsValue(*F)) {
        IRBuilder<> O(&*F->getEntryBlock().getFirstInsertionPt());
        if (DISubprogram *SP = F->getSubprogram())
          O.SetCurrentDebugLocation(DILocation::get(Cx, SP->getLine(), 0, SP));
        note(O, "blocking-body", F->getName());
      }
    }
  }

  // ccc entry points smrt.c drives the machines with.
  Function *cfn(StringRef Name, Type *Ret, ArrayRef<Type *> Args) {
    Function *F = Function::Create(FunctionType::get(Ret, Args, false), GlobalValue::ExternalLinkage, Name, &M);
    F->setVisibility(GlobalValue::HiddenVisibility);
    BasicBlock::Create(Cx, "entry", F);
    return F;
  }

  void entryPoints() {
    IRBuilder<> B(Cx);
    Function *Resume = cfn("blood_sm_resume", I1, {Ptr});
    B.SetInsertPoint(&Resume->getEntryBlock());
    intrinsic(B, Intrinsic::coro_resume, {Resume->getArg(0)});
    B.CreateRet(intrinsic(B, Intrinsic::coro_done, {Resume->getArg(0)}));
    Function *Done = cfn("blood_sm_done", I1, {Ptr});
    B.SetInsertPoint(&Done->getEntryBlock());
    B.CreateRet(intrinsic(B, Intrinsic::coro_done, {Done->getArg(0)}));
    Function *Enter = cfn("blood_sm_thread_enter", Void, {});
    B.SetInsertPoint(&Enter->getEntryBlock());
    if (Function *Attach = M.getFunction("__blood_arena_thread_attach"))
      B.CreateCall(Attach, {});
    B.CreateRetVoid();
    Function *Drop = cfn("blood_sm_destroy", Void, {Ptr});
    B.SetInsertPoint(&Drop->getEntryBlock());
    intrinsic(B, Intrinsic::coro_destroy, {Drop->getArg(0)});
    B.CreateRetVoid();
  }

  // Empties a placeholder of smloop.blood and leaves the builder in its new body.
  Function *fill(IRBuilder<> &B, StringRef Name) {
    Function *F = blood(("blood$std.rt." + Name + "$").str());
    F->deleteBody();
    F->setLinkage(GlobalValue::ExternalLinkage);
    F->setVisibility(GlobalValue::HiddenVisibility);
    for (Attribute::AttrKind K : {Attribute::Memory, Attribute::WillReturn, Attribute::NoFree, Attribute::NoSync})
      F->removeFnAttr(K);
    F->removeRetAttrs(AttributeMask().addAttribute(Attribute::Range));
    B.SetInsertPoint(BasicBlock::Create(Cx, "entry", F));
    B.SetCurrentDebugLocation(DebugLoc());
    return F;
  }

  void fillStubs(ArrayRef<Function *> Starts, ArrayRef<Function *> Jobs) {
    IRBuilder<> B(Cx);
    auto handle = [&](Function *F) { return B.CreateIntToPtr(F->getArg(0), Ptr); };
    auto ret = [&](Function *F, Value *V) {
      B.CreateRet(V ? B.CreateZExtOrTrunc(V, F->getReturnType()) : Constant::getNullValue(F->getReturnType()));
    };
    Function *Resume = fill(B, "sm_resume");
    Value *H = handle(Resume);
    intrinsic(B, Intrinsic::coro_resume, {H});
    ret(Resume, intrinsic(B, Intrinsic::coro_done, {H}));
    Function *Done = fill(B, "sm_done");
    ret(Done, intrinsic(B, Intrinsic::coro_done, {handle(Done)}));
    Function *Drop = fill(B, "sm_destroy");
    intrinsic(B, Intrinsic::coro_destroy, {handle(Drop)});
    ret(Drop, nullptr);
    Function *Start = fill(B, "sm_call_start");
    Value *Made = B.CreateCall(FunctionType::get(Ptr, {Ptr}, false), B.CreateIntToPtr(Start->getArg(0), Ptr),
                               {B.CreateIntToPtr(Start->getArg(1), Ptr)});
    ret(Start, B.CreatePtrToInt(Made, I64));
    Function *Pick = fill(B, "sm_starter");
    for (unsigned I = 0; I < Jobs.size(); I++) {
      BasicBlock *Hit = BasicBlock::Create(Cx, "hit", Pick);
      BasicBlock *Next = BasicBlock::Create(Cx, "next", Pick);
      B.CreateCondBr(B.CreateICmpEQ(Pick->getArg(0), B.CreatePtrToInt(Jobs[I], I64)), Hit, Next);
      B.SetInsertPoint(Hit);
      ret(Pick, B.CreatePtrToInt(Starts[I], I64));
      B.SetInsertPoint(Next);
    }
    ret(Pick, nullptr);
  }

  // The C functions that start a job's resumable body on its environment.
  SmallVector<Function *, 8> starts(ArrayRef<Function *> Jobs) {
    SmallVector<Function *, 8> Made;
    for (Function *F : Jobs) {
      Function *Start = cfn(("blood_sm_start." + F->getName()).str(), Ptr, {Ptr});
      Start->setLinkage(GlobalValue::InternalLinkage);
      Start->setVisibility(GlobalValue::DefaultVisibility);
      IRBuilder<> S(&Start->getEntryBlock());
      SmallVector<Value *, 2> Args{Start->getArg(0)};
      if (!F->getReturnType()->isVoidTy()) { // the job's result is dropped, as the pool drops it
        auto *Sink = new GlobalVariable(M, F->getReturnType(), false, GlobalValue::PrivateLinkage,
                                        Constant::getNullValue(F->getReturnType()), "sm.sink");
        Args.push_back(Sink);
      }
      CallInst *H = S.CreateCall(Clone[F], Args);
      H->setCallingConv(Clone[F]->getCallingConv());
      S.CreateRet(H);
      Made.push_back(Start);
    }
    return Made;
  }

  // blood_sm_starter(code): a C function that starts code's resumable body on an environment, or null.
  unsigned starter(ArrayRef<Function *> Jobs) {
    Function *Pick = cfn("blood_sm_starter", Ptr, {I64});
    IRBuilder<> B(&Pick->getEntryBlock());
    SmallVector<Function *, 8> Starts = starts(Jobs);
    for (unsigned I = 0; I < Jobs.size(); I++) {
      BasicBlock *Hit = BasicBlock::Create(Cx, "hit", Pick);
      BasicBlock *Next = BasicBlock::Create(Cx, "next", Pick);
      B.CreateCondBr(B.CreateICmpEQ(Pick->getArg(0), B.CreatePtrToInt(Jobs[I], I64)), Hit, Next);
      B.SetInsertPoint(Hit);
      B.CreateRet(Starts[I]);
      B.SetInsertPoint(Next);
    }
    B.CreateRet(ConstantPointerNull::get(cast<PointerType>(Ptr)));
    return Jobs.size();
  }

  Function *blood(StringRef Prefix) {
    Function *Found = nullptr;
    for (Function &F : M)
      if (!F.isDeclaration() && F.getName().starts_with(Prefix)) {
        if (Found)
          report_fatal_error(Twine("blood-suspend: more than one ") + Prefix);
        Found = &F;
      }
    if (!Found)
      report_fatal_error(Twine("blood-suspend: no ") + Prefix);
    return Found;
  }

  CallInst *call(IRBuilder<> &B, Function *F, ArrayRef<Value *> Args) {
    CallInst *C = B.CreateCall(F, Args);
    C->setCallingConv(F->getCallingConv());
    return C;
  }

  // What pool_run_on_exec does after a job: take one off the scope and wake who waits for the outcome
  // box. That is pool_done_at_cell, already inlined by now, so it is made again from its two calls.
  void jobDone() {
    Function *Page = blood("blood$std.rt.pool_page$");
    Function *Live = blood("blood$std.rt.live_done$");
    Function *Wake = blood("blood$std.rt.pool_done_wake_filtered$");
    Function *F = cfn("blood_sm_job_done", Void, {I64, I64});
    IRBuilder<> B(&F->getEntryBlock());
    Value *At = call(B, Page, {});
    Value *Before = call(B, Live, {F->getArg(0)});
    BasicBlock *Running = BasicBlock::Create(Cx, "running", F);
    BasicBlock *End = BasicBlock::Create(Cx, "end", F);
    B.CreateCondBr(B.CreateIsNotNull(At), Running, End);
    B.SetInsertPoint(Running);
    call(B, Wake, {At, Before, F->getArg(0), F->getArg(1)});
    B.CreateBr(End);
    B.SetInsertPoint(End);
    B.CreateRetVoid();
  }

  // pool_fork_with(live, code, env, pay, ..)  ->  smrt_fork(starter(code), live, env, pay) when code
  // has one. pool_fork itself is inlined into its callers by now.
  unsigned forks() {
    Function *Fork = blood("blood$std.rt.pool_fork_with$");
    SmallVector<CallInst *, 4> Sites;
    for (User *U : Fork->users())
      if (auto *C = dyn_cast<CallInst>(U); C && C->getCalledOperand() == Fork)
        Sites.push_back(C);
    for (CallInst *C : Sites) {
      for (unsigned I = 0; I < 4; I++)
        if (C->arg_size() < 4 || !C->getArgOperand(I)->getType()->isIntegerTy(64))
          report_fatal_error("blood-suspend: pool_fork_with does not look as expected");
      IRBuilder<> B(Cx);
      BasicBlock *Tail = splitOpen(B, C);
      Function *In = B.GetInsertBlock()->getParent();
      B.SetCurrentDebugLocation(C->getDebugLoc());
      BasicBlock *Ours = BasicBlock::Create(Cx, "sm.fork", In, Tail);
      BasicBlock *Pool = BasicBlock::Create(Cx, "sm.pool", In, Tail);
      CallInst *Start = B.CreateCall(M.getFunction("blood_sm_starter"), {C->getArgOperand(1)});
      B.CreateCondBr(B.CreateIsNull(Start), Pool, Ours);
      B.SetInsertPoint(Ours);
      B.CreateCall(host("smrt_fork", Void, {Ptr, I64, I64, I64}),
                   {Start, C->getArgOperand(0), C->getArgOperand(2), C->getArgOperand(3)});
      B.CreateBr(Tail);
      B.SetInsertPoint(Pool);
      CallInst *Same = cast<CallInst>(C->clone());
      B.Insert(Same);
      B.CreateBr(Tail);
      B.SetInsertPoint(Tail, Tail->begin());
      PHINode *R = B.CreatePHI(C->getType(), 2);
      C->replaceAllUsesWith(R);
      R->addIncoming(B.getTrue(), Ours);
      R->addIncoming(Same, Pool);
      C->eraseFromParent();
    }
    return Sites.size();
  }
};

struct BloodSuspend : PassInfoMixin<BloodSuspend> {
  static bool isRequired() { return true; }

  PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
    Function *Main = M.getFunction("main");
    if (!Main || Main->isDeclaration())
      return PreservedAnalyses::all();
    if (const char *Path = std::getenv("SUSPEND_DUMP")) { // the module as the pass gets it
      std::error_code Failed;
      raw_fd_ostream Out(Path, Failed);
      if (!Failed)
        M.print(Out, nullptr);
    }

    SetVector<Function *> Set;
    for (Function &F : M)
      if (!F.isDeclaration() && !isOpaque(F))
        for (Instruction &I : instructions(F))
          if (auto *C = dyn_cast<CallBase>(&I); C && waitOf(*C) != Wait::None) {
            Set.insert(&F);
            break;
          }
    // Callers of the set join it, and so does code that calls through a pointer of the shape of a
    // member used as a value, until nothing changes.
    for (bool Changed = true; Changed;) {
      Changed = false;
      for (unsigned I = 0; I < Set.size(); I++)
        for (User *U : Set[I]->users())
          if (auto *C = dyn_cast<CallBase>(U); C && C->getCalledOperand() == Set[I]) {
            Function *Caller = C->getFunction();
            if (!isOpaque(*Caller) && Caller != Main)
              Changed |= Set.insert(Caller);
          }
      DenseSet<Shape> Shapes;
      for (Function *F : Set)
        if (usedAsValue(*F))
          Shapes.insert(shapeOf(*F));
      for (Function &G : M)
        if (!G.isDeclaration() && !isOpaque(G) && &G != Main && !Set.contains(&G))
          for (Instruction &I : instructions(G))
            if (auto *C = dyn_cast<CallInst>(&I);
                C && isIndirect(*C) && Shapes.contains({C->getFunctionType(), C->getCallingConv()})) {
              Changed |= Set.insert(&G);
              break;
            }
    }
    for (Function *F : Set)
      if (F->isVarArg())
        report_fatal_error(Twine("blood-suspend: variadic ") + F->getName());

    // A forked job is a generated thunk used as a value: (ptr env).
    SmallVector<Function *, 8> Jobs;
    for (Function *F : Set)
      if (F->getName().starts_with("qfnthunk_") && usedAsValue(*F) && F->arg_size() == 1)
        Jobs.push_back(F);
    if (Jobs.empty()) {
      say("blood-suspend: no forked job reaches a wait");
      return PreservedAnalyses::all();
    }

    Builder B(M);
    for (Function &F : M)
      B.BloodLoop |= !F.isDeclaration() && F.getName().starts_with("blood$std.rt.sm_starter$");
    for (Function *F : Set)
      B.declare(F);
    for (Function *F : Set)
      if (usedAsValue(*F))
        B.Values[shapeOf(*F)].push_back(F);
    DenseSet<Shape> Called;
    for (Function *F : Set)
      for (Instruction &I : instructions(*F))
        if (auto *C = dyn_cast<CallInst>(&I); C && isIndirect(*C))
          Called.insert({C->getFunctionType(), C->getCallingConv()});
    for (auto &[S, Fs] : B.Values)
      if (Called.contains(S))
        B.picker(S, Fs);
    for (Function *F : Set)
      B.define(F, Set);
    unsigned Started = Jobs.size(), Forks = 0;
    if (B.BloodLoop) {
      B.fillStubs(B.starts(Jobs), Jobs);
    } else {
      B.entryPoints();
      B.starter(Jobs);
      B.jobDone();
      Forks = B.forks();
    }

    for (Function *F : Set) {
      bool Arena = false;
      for (Instruction &I : instructions(*F))
        for (Value *Op : I.operands())
          Arena |= Op->getName().starts_with("__blood_arena_");
      say("blood-suspend: can wait: " + F->getName() + (Arena ? " (touches the arena)" : ""));
    }
    say(Twine("blood-suspend: run loop: ") + (B.BloodLoop ? "std/rt/smloop.blood" : "smrt.c (C first proof)"));
    say("blood-suspend: " + Twine(Set.size()) + " functions can wait, " + Twine(Started) + " job bodies, " +
        Twine(Forks) + " fork sites, " + Twine(B.Sites) + " pausable calls through pointers");
    return PreservedAnalyses::none();
  }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK PassPluginLibraryInfo llvmGetPassPluginInfo() {
  return {LLVM_PLUGIN_API_VERSION, "blood-suspend", "1", [](PassBuilder &PB) {
            auto Add = [](ModulePassManager &MPM) {
              MPM.addPass(BloodSuspend());
              MPM.addPass(CoroEarlyPass());
              MPM.addPass(createModuleToPostOrderCGSCCPassAdaptor(CoroSplitPass(true)));
              MPM.addPass(CoroCleanupPass());
            };
            PB.registerFullLinkTimeOptimizationEarlyEPCallback(
                [Add](ModulePassManager &MPM, OptimizationLevel) { Add(MPM); });
            PB.registerPipelineParsingCallback(
                [Add](StringRef Name, ModulePassManager &MPM, ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name != "blood-suspend")
                    return false;
                  Add(MPM);
                  return true;
                });
          }};
}
