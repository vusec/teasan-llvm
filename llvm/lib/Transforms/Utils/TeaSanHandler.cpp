#include "llvm/Transforms/Utils/TeaSanHandler.h"

/* == Configuration of Speculation Handlers == */
std::unordered_map<std::string, TeaSanHandlerConfig> Handlers = {
  {
    "teasan_handler_extend_clflush",
    TeaSanHandlerConfig {
      .is_inline = true,
      .is_leaking = false,

      .insert_cb = [](llvm::Module *M, llvm::BranchInst *BI) {
        // NOP
      }
    },
  },
  {
    "teasan_handler_extend_lockxchg",
    TeaSanHandlerConfig {
      .is_inline = true,
      .is_leaking = false,

      .insert_cb = [](llvm::Module *M, llvm::BranchInst *BI) {
        // NOP
      }
    },
  },
  {
    "teasan_handler_divert_smc",
    TeaSanHandlerConfig {
      .is_inline = false,
      .is_leaking = true,

      .insert_cb = [](llvm::Module *M, llvm::BranchInst *BI) {
        // NOP
      }
    },
  },
  {
    "teasan_handler_divert_rsb",
    TeaSanHandlerConfig {
      .is_inline = false,
      .is_leaking = true,

      .insert_cb = [](llvm::Module *M, llvm::BranchInst *BI) {
        // Make sure this function does not get a stack 'redzone' (padding). Otherwise -> crash
        // Normally the compiler would detect & prevent this, but we are doing weird things
        llvm::Function *F = BI->getFunction();
        F->addFnAttr(llvm::Attribute::NoRedZone);
      }
    },
  },


  /*
    How to add a new speculation handler:
    1. Add it to the correct code file
    2. Duplicate the entry below and insert above
    3. Configure options according to the properties of your handler
    4. profit

  {
    "name_of_handler_func",
    TeaSanHandlerConfig {
      .is_inline = false,
      .is_leaking = false,

      .insert_cb = [](llvm::Module *M, llvm::BranchInst *BI) {
        // NOP
      }
    },
  },

  */
};
