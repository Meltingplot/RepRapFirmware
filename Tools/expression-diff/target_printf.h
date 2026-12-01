// Included first into every file of the expression-diff build (variant "diff" of ../expression-fuzz/Makefile): PRIu64 as on the board.
// arm-none-eabi's newlib has "llu" for uint64_t (unsigned long long), x86-64 glibc "lu" (unsigned long). RRFLibraries' printf reads "%lu"
// as an int (FormattedPrinter::Print, src/General/SafeVsnprintf.cpp:663-676 and :743-756), so ExpressionValue::AppendAsString would print
// only the low 32 bits of a Uint64 (src/ObjectModel/ObjectModel.cpp:60-62). With "llu" it reads the 64 bits that the board reads.

#ifndef EXPRESSION_DIFF_TARGET_PRINTF_H
#define EXPRESSION_DIFF_TARGET_PRINTF_H

#include <cinttypes>
#undef PRIu64
#define PRIu64 "llu"

#endif
