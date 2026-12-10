#ifndef LIBASR_PASS_EXISTENTIAL_STRING_ARRAY_H
#define LIBASR_PASS_EXISTENTIAL_STRING_ARRAY_H

#include <libasr/asr.h>
#include <libasr/utils.h>

namespace LCompilers {

    void pass_existential_string_array(Allocator &al, ASR::TranslationUnit_t &unit,
                                       const PassOptions &pass_options);

} // namespace LCompilers

#endif // LIBASR_PASS_EXISTENTIAL_STRING_ARRAY_H
