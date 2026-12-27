#ifndef GBA_TRANSLATE_H
#define GBA_TRANSLATE_H

#include "gba/types.h"
#include "gba/rom.h"
#include "gba/arm.h"
#include "gba/thumb.h"
#include "gba/analysis.h"
#include <stdio.h>

/* Translation context */
typedef struct {
    const GbaRom* rom;
    const AnalysisCtx* analysis;
    FILE* out;              /* Output C file */
    int indent;             /* Current indentation level */
    /* Current function's local block addresses (for goto validation) */
    u32* local_blocks;
    int num_local_blocks;
    /* Continuation of this function's setjmp call (0 = none): a longjmp
     * comes back there from wherever the function is, see emit_called */
    u32 setjmp_resume;
} TranslateCtx;

/* Create a translator context. `out` is the output file to write C code to. */
TranslateCtx* translate_create(const GbaRom* rom, const AnalysisCtx* analysis, FILE* out);

/* Free a translator context. Does NOT close the output file. */
void translate_free(TranslateCtx* ctx);

/* Emit the C runtime header (register file, bus access macros, etc.) */
void translate_emit_header(TranslateCtx* ctx);

/* Emit the C runtime footer (main function, etc.) */
void translate_emit_footer(TranslateCtx* ctx);

/* Translate a single function to C code. */
void translate_function(TranslateCtx* ctx, const Function* func);

/* Translate all discovered functions. */
void translate_all(TranslateCtx* ctx);

/* Translate to multiple C files in a directory. Creates files like:
 *   outdir/funcs_000.c, funcs_001.c, ... (functions, ~500 per file)
 *   outdir/game.h (forward declarations)
 *   outdir/game_entry.c (entry point)
 *   outdir/CMakeLists.txt (build system)
 * Returns number of files created, or -1 on error. */
int translate_multi(const GbaRom* rom, const AnalysisCtx* analysis, const char* outdir);

/* Byte budget for funcs_*.c packing in translate_multi (bytes; 0 = the legacy
 * fixed per-file function count). Set from the CLI (--func-file-mb) before
 * calling translate_multi. Packing is source-neutral (identical emitted C per
 * function) but not object-neutral; see the note in translate.c. */
extern long long g_func_file_budget;

/* Translate a single ARM instruction to C statements. */
void translate_arm_insn(TranslateCtx* ctx, const ArmInsn* insn, u32 addr);

/* Translate a single Thumb instruction to C statements. */
void translate_thumb_insn(TranslateCtx* ctx, const ThumbInsn* insn, u32 addr);

#endif /* GBA_TRANSLATE_H */
