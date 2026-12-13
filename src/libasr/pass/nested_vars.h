#ifndef LIBASR_PASS_NESTED_VARS_H
#define LIBASR_PASS_NESTED_VARS_H

#include <libasr/asr.h>
#include <libasr/utils.h>
#include <set>

#include <utility>
#include <vector>

namespace LCompilers {

    void pass_nested_vars(Allocator &al, ASR::TranslationUnit_t &unit,
                                const PassOptions &pass_options);

    // The variables of `program` that its internal procedures use through
    // host association, which pass_nested_vars moves into a module, each
    // with the location of its first such use, in source order.
    std::vector<std::pair<ASR::symbol_t*, Location>> host_associated_variables(
        Allocator &al, const ASR::Program_t &program);

    // Lower host frames only for the specified top-level host procedures or
    // programs (and their nested internal procedures).
    void pass_nested_vars_for_hosts(Allocator &al, ASR::TranslationUnit_t &unit,
                                const PassOptions &pass_options,
                                const std::set<ASR::symbol_t*> &hosts);

} // namespace LCompilers

#endif // LIBASR_PASS_NESTED_VARS_H
