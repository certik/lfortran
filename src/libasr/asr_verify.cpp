#include <libasr/containers.h>
#include <libasr/exception.h>
#include <libasr/asr_utils.h>
#include <libasr/asr_side_effect.h>
#include <libasr/asr_verify.h>
#include <libasr/asr_type_intern_visitor.h>
#include <libasr/utils.h>
#include <libasr/pass/intrinsic_function_registry.h>
#include <libasr/pass/intrinsic_array_function_registry.h>
#include <libasr/pass/gpu_loop_utils.h>
#include <libasr/pass/gpu_kernel_abi.h>
#include <libasr/pass/gpu_offload_array_reduction.h>
#include <unordered_map>
#include <unordered_set>
#include <libasr/pass/gpu_offload_rewrite.h>
#include <libasr/pass/intent_out_deallocate.h>

#include <algorithm>
#include <optional>
#include <set>

namespace LCompilers {

namespace ASR {

using ASRUtils::symbol_name;
using ASRUtils::symbol_parent_symtab;
using ASRUtils::typed_expr_type;
using ASRUtils::is_procedure_type;
using ASRUtils::is_struct_like_type;

bool valid_char(char c) {
    if (c >= 'a' && c <= 'z') return true;
    if (c >= 'A' && c <= 'Z') return true;
    if (c >= '0' && c <= '9') return true;
    if (c == '_') return true;
    return false;
}

bool valid_name(const char *s) {
    if (s == nullptr) return false;
    std::string name = s;
    if (name.size() == 0) return false;
    for (size_t i=0; i<name.size(); i++) {
        if (!valid_char(s[i])) return false;
    }
    return true;
}

// Whether each reference to the local view `local` is an actual argument of
// a call, as the placeholder the optional-argument pass passes for an absent
// optional view argument is.
class AbsentViewActual : public BaseWalkVisitor<AbsentViewActual>
{
public:
    const Variable_t &local;
    size_t references = 0;
    size_t actuals = 0;

    AbsentViewActual(const Variable_t &local_) : local(local_) {}

    void visit_Var(const Var_t &x) {
        if (ASRUtils::symbol_get_past_external(x.m_v) == &local.base) references++;
    }

    void count_actuals(const call_arg_t *args, size_t n) {
        for (size_t i = 0; i < n; i++) {
            if (args[i].m_value && is_a<Var_t>(*args[i].m_value) &&
                    ASRUtils::symbol_get_past_external(
                        down_cast<Var_t>(args[i].m_value)->m_v) == &local.base) {
                actuals++;
            }
        }
    }

    void visit_FunctionCall(const FunctionCall_t &x) {
        count_actuals(x.m_args, x.n_args);
        BaseWalkVisitor::visit_FunctionCall(x);
    }

    void visit_SubroutineCall(const SubroutineCall_t &x) {
        count_actuals(x.m_args, x.n_args);
        BaseWalkVisitor::visit_SubroutineCall(x);
    }

    void visit_TraitFunctionCall(const TraitFunctionCall_t &x) {
        count_actuals(x.m_args, x.n_args);
        BaseWalkVisitor::visit_TraitFunctionCall(x);
    }

    void visit_TraitSubroutineCall(const TraitSubroutineCall_t &x) {
        count_actuals(x.m_args, x.n_args);
        BaseWalkVisitor::visit_TraitSubroutineCall(x);
    }
};

class ConcreteInitializer : public BaseWalkVisitor<ConcreteInitializer>
{
public:
    bool concrete = true;

    void visit_TypeParameter(const TypeParameter_t & /*x*/) {
        concrete = false;
    }
};

bool valid_module_dep_name(const char *s) {
    if (s == nullptr) return false;
    std::string name = s;
    auto at = name.find('@');
    if (at == std::string::npos) {
        return valid_name(s);
    }
    return valid_name(name.substr(0, at).c_str())
        && valid_name(name.substr(at + 1).c_str());
}

// Finds the rank of the `select rank` block whose body is `block` and whose
// selector is `selector`; `rank` stays -1 if `block` is not such a block.
class SelectRankBlockFinder : public BaseWalkVisitor<SelectRankBlockFinder>
{
public:
    const ASR::symbol_t *selector;
    const ASR::symbol_t *block;
    int64_t rank = -1;

    SelectRankBlockFinder(const ASR::symbol_t *selector,
        const ASR::symbol_t *block) : selector(selector), block(block) {}

    void visit_SelectRank(const SelectRank_t &x) {
        if (ASR::is_a<ASR::Var_t>(*x.m_selector) &&
                ASRUtils::symbol_get_past_external(
                    ASR::down_cast<ASR::Var_t>(x.m_selector)->m_v) == selector) {
            for (size_t i = 0; i < x.n_body; i++) {
                if (!ASR::is_a<ASR::RankExpr_t>(*x.m_body[i])) {
                    continue;
                }
                ASR::RankExpr_t *rank_expr = ASR::down_cast<ASR::RankExpr_t>(x.m_body[i]);
                for (size_t j = 0; j < rank_expr->n_body; j++) {
                    if (ASR::is_a<ASR::BlockCall_t>(*rank_expr->m_body[j]) &&
                            ASR::down_cast<ASR::BlockCall_t>(
                                rank_expr->m_body[j])->m_m == block &&
                            ASR::is_a<ASR::IntegerConstant_t>(*rank_expr->m_rank)) {
                        int64_t r = -1;
                        if (ASRUtils::extract_int64_from_constant(rank_expr->m_rank, r)) {
                            rank = r;
                        }
                    }
                }
            }
        }
        BaseWalkVisitor<SelectRankBlockFinder>::visit_SelectRank(x);
    }
};

class VerifyVisitor : public BaseWalkVisitor<VerifyVisitor>
{
private:
    // For checking correct parent symbtab relationship
    SymbolTable *current_symtab;
    bool check_external;
    diag::Diagnostics &diagnostics;
    std::string current_name;

    // For checking that all symtabs have a unique ID.
    // We first walk all symtabs, and then we check that everything else
    // points to them (i.e., that nothing points to some symbol table that
    // is not part of this ASR).
    std::map<uint64_t,SymbolTable*> id_symtab_map;
    std::vector<std::string> function_dependencies;
    std::vector<std::string> module_dependencies;
    std::vector<std::string> variable_dependencies;

    std::set<std::pair<uint64_t, std::string>> const_assigned;
    // The members of one name of the constraints of a parameter and their
    // requirement procedures.
    std::map<std::pair<ASR::symbol_t*, std::string>,
        std::vector<std::pair<ASR::symbol_t*, ASR::symbol_t*>>> trait_callables;
    std::unordered_map<const SymbolTable*, std::unordered_set<const StructType_t*>> visited_struct_types;

    // checks whether we've visited any `Var`, which isn't a global `Variable`
    bool non_global_symbol_visited;
    bool _is_return_type_string;
    bool _return_var_or_intent_out = false;
    bool _processing_dims = false;
    bool _inside_call = false;
    const ASR::asr_t* _buffer_cast_expr = nullptr;
    const ASR::Variable_t* _buffer_cast_dummy = nullptr;
    ASR::expr_t* _buffer_cast_formal_expr = nullptr;
    bool _inside_array_physical_cast_type = false;
    bool _processing_assumed_rank_array = false;
    bool _processing_unbounded_pointer_array = false;
    // True while the symbols of a template are visited. A named constant of a
    // template whose initializer reads a deferred constant has no compile-time
    // value until the template is instantiated.
    bool _inside_template = false;
    bool _inside_trait_subroutine = false;
    const ASR::expr_t* current_expr {}; // current expression being visited 
    // Procedures whose effect flags must retain the trait lifecycle effects
    // they reach. They are checked once the whole unit has been verified, so
    // the summary only follows references the verifier has already checked.
    std::vector<const Function_t*> trait_lifecycle_callers;

public:
    // See ASRVerifyOptions::string_length_arguments.
    bool check_string_length_arguments = false;
    // See ASRVerifyOptions::string_format_array_args.
    bool check_string_format_array_args = false;
    // See ASRVerifyOptions::intrinsic_function.
    bool check_intrinsic_function = false;
    // See ASRVerifyOptions::skip_bodies_defined_elsewhere.
    bool skip_bodies_defined_elsewhere = false;
    // See ASRVerifyOptions::nested_vars.
    bool check_nested_vars = false;
    // The StringFormats whose arguments are the items of a READ statement.
    std::set<const StringFormat_t*> input_formats;

    VerifyVisitor(bool check_external,
        diag::Diagnostics &diagnostics) : check_external{check_external},
        diagnostics{diagnostics}, non_global_symbol_visited{false}, _is_return_type_string{false} {}

    // Requires the condition `cond` to be true. Raise an exception otherwise.
    #define require(cond, error_msg) do { if (!(cond)) ASRUtils::require_impl(false, (error_msg), x.base.base.loc, diagnostics); } while (0);
    #define require_with_loc(cond, error_msg, loc) do { if (!(cond)) ASRUtils::require_impl(false, (error_msg), (loc), diagnostics); } while (0);
    #define require_id(cond, error_code, error_msg) do { if (!(cond)) ASRUtils::require_impl(false, (error_code), (error_msg), x.base.base.loc, diagnostics); } while (0);
    #define require_with_loc_id(cond, error_code, error_msg, loc) do { if (!(cond)) ASRUtils::require_impl(false, (error_code), (error_msg), (loc), diagnostics); } while (0);
    // Type equality uses the expression only to resolve the struct symbol it
    // refers to, which requires dereferencing ExternalSymbol. Before externals
    // are resolved that is not possible, so drop the expression context and
    // let the comparison fall back to a structural one.
    ASR::expr_t* type_context(ASR::expr_t *e) {
        return check_external ? e : nullptr;
    }

    static bool in_loaded_module(const SymbolTable *scope) {
        for (; scope; scope = scope->parent) {
            if (scope->asr_owner && ASR::is_a<ASR::symbol_t>(*scope->asr_owner)) {
                auto *owner = ASR::down_cast<ASR::symbol_t>(scope->asr_owner);
                if (ASR::is_a<ASR::Module_t>(*owner)) {
                    return ASR::down_cast<ASR::Module_t>(owner)->m_loaded_from_mod;
                }
            }
        }
        return false;
    }

    // Returns true if the `symtab_ID` (sym->symtab->parent) is the current
    // symbol table `symtab` or any of its parents *and* if the symbol in the
    // symbol table is equal to `sym`. It returns false otherwise, such as in the
    // case when the symtab is in a different module or if the `sym`'s symbol table
    // does not actually contain it.
    bool symtab_in_scope(const SymbolTable *symtab, const ASR::symbol_t *sym) {
        unsigned int symtab_ID = symbol_parent_symtab(sym)->counter;
        char *sym_name = symbol_name(sym);
        const SymbolTable *s = symtab;
        while (s != nullptr) {
            if (s->counter == symtab_ID) {
                ASR::symbol_t *sym2 = s->get_symbol(sym_name);
                if (sym2) {
                    if (sym2 == sym) {
                        // The symbol table was found and the symbol `sym` is in it
                        return true;
                    } else {
                        diagnostics.message_label("The symbol table was found and the symbol in it shares the name, but is not equal to `sym`",
                        {sym->base.loc}, "failed here", diag::Level::Error, diag::Stage::ASRVerify);
                        return false;
                    }
                } else {
                    diagnostics.message_label("The symbol table was found, but the symbol `sym` is not in it",
                        {sym->base.loc}, "failed here", diag::Level::Error, diag::Stage::ASRVerify);
                    return false;
                }
            }
            s = s->parent;
        }
        diagnostics.message_label("The symbol table was not found in the scope of `symtab`.",
                        {sym->base.loc}, "failed here", diag::Level::Error, diag::Stage::ASRVerify);
        return false;
    }

    // The initializer a Module, a Program or the TranslationUnit names must
    // be a real, argument-less procedure of that owner's own scope, so that a
    // backend can lower the link without searching or guessing. The
    // initializer of a Program is an internal procedure of the program, which
    // the program calls first: after the nested_vars pass, it takes the
    // program's frame when it initializes variables of the program.
    void verify_global_init(const char *global_init, SymbolTable *scope,
            const std::string &owner, const Location &loc) {
        if (global_init == nullptr) return;
        ASR::symbol_t *sym = scope->get_symbol(global_init);
        ASRUtils::require_impl(sym != nullptr,
            owner + "::m_global_init must name a symbol of " + owner +
            "'s own symbol table, but " + std::string(global_init) +
            " is not in it", loc, diagnostics);
        ASRUtils::require_impl(sym != nullptr && ASR::is_a<ASR::Function_t>(*sym),
            owner + "::m_global_init must name a Function", loc, diagnostics);
        ASR::Function_t *fn = ASR::down_cast<ASR::Function_t>(sym);
        bool program_frame = owner == "Program" &&
            fn->n_args == 1 && takes_frame(fn);
        ASRUtils::require_impl((fn->n_args == 0 || program_frame) &&
                fn->m_return_var == nullptr,
            owner + "::m_global_init must name a subroutine taking no "
            "arguments", loc, diagnostics);
    }

    void visit_TranslationUnit(const TranslationUnit_t &x) {
        current_symtab = x.m_symtab;
        require(x.m_symtab != nullptr,
            "The TranslationUnit::m_symtab cannot be nullptr");
        // Interactive evaluation chains one TranslationUnit per cell, each
        // scope parented to the previous cell's, so that later cells see
        // earlier declarations and may shadow them. Outside that, a
        // TranslationUnit is the root and has no parent.
        require(x.m_symtab->parent == nullptr ||
                ASRUtils::is_tu_scope(x.m_symtab->parent),
            "The TranslationUnit::m_symtab->parent must be nullptr or the "
            "symbol table of another TranslationUnit");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "TranslationUnit::m_symtab->counter must be unique");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The TranslationUnit::m_symtab::asr_owner must point to itself");
        require(down_cast2<TranslationUnit_t>(current_symtab->asr_owner)->m_symtab == current_symtab,
            "The asr_owner invariant failed");
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        verify_global_init(x.m_global_init, x.m_symtab, "TranslationUnit",
            x.base.base.loc);
        for (auto &a : x.m_symtab->get_scope()) {
            this->visit_symbol(*a.second);
        }
        for (size_t i=0; i<x.n_items; i++) {
            asr_t *item = x.m_items[i];
            require(is_a<stmt_t>(*item) || is_a<expr_t>(*item),
                "TranslationUnit::m_items must be either stmt or expr");
            if (is_a<stmt_t>(*item)) {
                this->visit_stmt(*down_cast<stmt_t>(item));
            } else {
                this->visit_expr(*down_cast<expr_t>(item));
            }
        }
        verify_reached_trait_lifecycle_effects(x);
        current_symtab = nullptr;
    }

    void verify_reached_trait_lifecycle_effects(const TranslationUnit_t &unit) {
        if (trait_lifecycle_callers.empty()) return;
        ASR::TraitLifecycleSummary summary(unit.m_symtab);
        for (const Function_t *caller : trait_lifecycle_callers) {
            require_with_loc_id(summary.effect(const_cast<Function_t&>(*caller)) !=
                    ASR::TraitLifecycleSummary::Effect::Lifecycle,
                "asr.verify.trait_owner.reached_lifecycle_effects",
                "A procedure must retain the unchecked dynamic trait lifecycle "
                "effects of the procedures it calls", caller->base.base.loc);
        }
    }

    void visit_Select(const Select_t& x) {
        bool fall_through = false;
        for( size_t i = 0; i < x.n_body; i++ ) {
            if( ASR::is_a<ASR::CaseStmt_t>(*x.m_body[i]) ) {
                ASR::CaseStmt_t* case_stmt_t = ASR::down_cast<ASR::CaseStmt_t>(x.m_body[i]);
                fall_through = fall_through || case_stmt_t->m_fall_through;
            }
        }
        require(fall_through == x.m_enable_fall_through,
            "Select_t::m_enable_fall_through should be " +
            std::to_string(x.m_enable_fall_through));
        BaseWalkVisitor<VerifyVisitor>::visit_Select(x);
    }

    // --------------------------------------------------------
    // symbol instances:

    void visit_Program(const Program_t &x) {
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_symtab != nullptr,
            "The Program::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The Program::m_symtab->parent is not the right parent");
        require(ASRUtils::is_tu_scope(x.m_symtab->parent),
            "The Program::m_symtab's parent must be TranslationUnit");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "Program::m_symtab->counter must be unique");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The X::m_symtab::asr_owner must point to X");
        require(ASRUtils::symbol_symtab(down_cast<symbol_t>(current_symtab->asr_owner)) == current_symtab,
            "The asr_owner invariant failed");
        require(x.m_name, "Program name is required");
        if (x.n_dependencies > 0) {
            require(x.m_dependencies,
            std::string(x.m_name) + "::m_dependencies is required");
        }
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        verify_global_init(x.m_global_init, x.m_symtab, "Program",
            x.base.base.loc);
        for (auto &a : x.m_symtab->get_scope()) {
            this->visit_symbol(*a.second);
        }
        for (size_t i=0; i<x.n_body; i++) {
            LCOMPILERS_ASSERT(x.m_body[i]);
            visit_stmt(*x.m_body[i]);
        }
        verify_frames_bound(x.m_symtab, x.m_body, x.n_body);
        current_symtab = parent_symtab;
    }

    // A BLOCK DATA program unit only declares data: what it gives the
    // program are the initial values of its common blocks.
    void visit_BlockData(const BlockData_t &x) {
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_symtab != nullptr,
            "The BlockData::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The BlockData::m_symtab->parent is not the right parent");
        require(ASRUtils::is_tu_scope(x.m_symtab->parent),
            "The BlockData::m_symtab's parent must be TranslationUnit");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "BlockData::m_symtab->counter must be unique");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The X::m_symtab::asr_owner must point to X");
        require(x.m_name, "BlockData name is required");
        verify_unique_dependencies(x.m_dependencies, x.n_dependencies,
            x.m_name, x.base.base.loc);
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        for (auto &a : x.m_symtab->get_scope()) {
            require_id(!ASR::is_a<ASR::Function_t>(*a.second),
                "asr.verify.block_data.no_procedure",
                "BlockData '" + std::string(x.m_name) +
                "' cannot contain the procedure '" + a.first + "'");
            this->visit_symbol(*a.second);
        }
        current_symtab = parent_symtab;
    }

    void visit_AssociateBlock(const AssociateBlock_t& x) {
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_symtab != nullptr,
            "The AssociateBlock::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The AssociateBlock::m_symtab->parent is not the right parent");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "AssociateBlock::m_symtab->counter must be unique");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The X::m_symtab::asr_owner must point to X");
        require(ASRUtils::symbol_symtab(down_cast<symbol_t>(current_symtab->asr_owner)) == current_symtab,
            "The asr_owner invariant failed");
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        for (auto &a : x.m_symtab->get_scope()) {
            this->visit_symbol(*a.second);
        }
        for (size_t i=0; i<x.n_body; i++) {
            visit_stmt(*x.m_body[i]);
        }
        current_symtab = parent_symtab;
    }

    // A generic name resolves to one of its specific procedures, so every
    // entry has to be something that can be called. A specific of a generic
    // interface may also be a generic procedure (DI extension E6).
    void verify_specific_procedures(const std::string &what,
            symbol_t **procs, size_t n_procs, const Location &loc,
            bool allow_generic = false) {
        for (size_t i = 0; i < n_procs; i++) {
            require_with_loc_id(procs[i] != nullptr,
                "asr.verify.generic_procedure.specific_is_procedure",
                what + " cannot have a null specific procedure", loc);
            ASR::symbol_t *proc = check_external
                ? ASRUtils::symbol_get_past_external(procs[i]) : procs[i];
            require_with_loc_id(proc != nullptr &&
                    (ASR::is_a<ASR::Function_t>(*proc) ||
                     ASR::is_a<ASR::StructMethodDeclaration_t>(*proc) ||
                     ASR::is_a<ASR::GenericProcedure_t>(*proc) ||
                     ASR::is_a<ASR::ExternalSymbol_t>(*proc) ||
                     (allow_generic && ASR::is_a<ASR::Template_t>(*proc) &&
                      ASRUtils::trait_method_function(proc) != nullptr)),
                "asr.verify.generic_procedure.specific_is_procedure",
                what + " specific procedure '" +
                std::string(ASRUtils::symbol_name(procs[i])) +
                "' must be a procedure, not " +
                ASRUtils::symbol_type_name(*procs[i]), loc);
        }
    }

    void visit_GenericProcedure(const GenericProcedure_t& x) {
        require(x.m_name != nullptr,
            "GenericProcedure::m_name cannot be nullptr");
        std::string gen_name = x.m_name;
        require(x.m_parent_symtab != nullptr,
            gen_name + "::m_parent_symtab cannot be nullptr");
        verify_specific_procedures("GenericProcedure '" + gen_name + "'",
            x.m_procs, x.n_procs, x.base.base.loc, true);
    }

    // A namelist group is a list of variables; I/O reads and writes each one
    // by its declared type.
    void visit_Namelist(const Namelist_t& x) {
        require(x.m_group_name != nullptr,
            "Namelist::m_group_name cannot be nullptr");
        for (size_t i = 0; i < x.n_var_list; i++) {
            require(x.m_var_list[i] != nullptr,
                "Namelist '" + std::string(x.m_group_name) +
                "' cannot have a null member");
            ASR::symbol_t *member = check_external
                ? ASRUtils::symbol_get_past_external(x.m_var_list[i])
                : x.m_var_list[i];
            require_id(member != nullptr &&
                    (ASR::is_a<ASR::Variable_t>(*member) ||
                     ASR::is_a<ASR::ExternalSymbol_t>(*member)),
                "asr.verify.namelist.member_is_variable",
                "Namelist '" + std::string(x.m_group_name) + "' member '" +
                std::string(ASRUtils::symbol_name(x.m_var_list[i])) +
                "' must be a variable, not " +
                ASRUtils::symbol_type_name(*x.m_var_list[i]));
        }
    }

    // A common block view lays out storage that its variables share. Each
    // variable it places is a local of the view's own scope that names the
    // view as its common block, so that a backend finds the storage of a
    // variable from the variable and the layout of the storage from the view
    // alone. An association places its variable relative to one placed
    // before it, so the layout is computed in one pass in this order.
    void visit_CommonBlock(const CommonBlock_t &x) {
        require(x.m_name != nullptr,
            "CommonBlock::m_name cannot be nullptr");
        std::string name = std::string(x.m_name);
        std::string view = "CommonBlock '" + name + "'";
        SymbolTable *symtab = x.m_parent_symtab;
        require(symtab != nullptr,
            view + "::m_parent_symtab cannot be nullptr");
        require(symtab->get_symbol(name) == &x.base,
            view + " is not the symbol of its own name in its parent symbol "
            "table");
        require(current_symtab == symtab,
            view + " is not in the symbol table it records as its parent");
        // The global scope of interactive evaluation is a scoping unit too.
        ASR::symbol_t *owner = ASRUtils::get_asr_owner(&x.base);
        require_id((owner != nullptr && (ASR::is_a<ASR::Program_t>(*owner) ||
                ASR::is_a<ASR::Function_t>(*owner) ||
                ASR::is_a<ASR::Module_t>(*owner) ||
                ASR::is_a<ASR::BlockData_t>(*owner))) ||
                (owner == nullptr && symtab->asr_owner != nullptr &&
                    symtab->asr_owner->type == ASR::asrType::unit),
            "asr.verify.common_block.owner",
            view + " must belong to a program, a procedure, a module, a "
            "block data program unit or the global scope");
        require_id(x.m_link_name != nullptr && x.m_link_name[0] != '\0',
            "asr.verify.common_block.link_name",
            view + " must have a link name");
        require_id(x.m_abi == ASR::abiType::Source ||
                x.m_abi == ASR::abiType::BindC,
            "asr.verify.common_block.abi",
            view + " must have the Source or the BindC ABI");
        require_id(x.m_storage == ASR::storage_typeType::Default ||
                x.m_storage == ASR::storage_typeType::Save ||
                x.m_storage == ASR::storage_typeType::Threadprivate,
            "asr.verify.common_block.storage",
            view + " must have Default, Save or Threadprivate storage");
        require_id(x.n_members > 0,
            "asr.verify.common_block.members",
            view + " must have at least one member");
        std::set<const ASR::symbol_t*> placed;
        bool initialized = false;
        auto check_placed = [&](ASR::symbol_t *sym, const std::string &what) {
            require_id(sym != nullptr && ASR::is_a<ASR::Variable_t>(*sym),
                "asr.verify.common_block.member_is_variable",
                view + " " + what + " must be a variable of the same scope" +
                (sym ? ", not " + ASRUtils::symbol_type_name(*sym) : ""));
            ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(sym);
            std::string v_name = std::string(v->m_name);
            require_id(v->m_parent_symtab == symtab &&
                    symtab->get_symbol(v_name) == sym,
                "asr.verify.common_block.member_in_scope",
                view + " " + what + " '" + v_name +
                "' must be a variable of the same scope");
            require_id(v->m_common_block == &x.base,
                "asr.verify.common_block.back_link",
                view + " " + what + " '" + v_name +
                "' must name the view as its common block");
            require_id(placed.insert(sym).second,
                "asr.verify.common_block.unique",
                view + " places '" + v_name + "' more than once");
            initialized = initialized || v->m_symbolic_value != nullptr ||
                v->m_value != nullptr;
        };
        for (size_t i = 0; i < x.n_members; i++) {
            check_placed(x.m_members[i], "member");
        }
        for (size_t i = 0; i < x.n_associations; i++) {
            const ASR::common_association_t &a = x.m_associations[i];
            require_with_loc(a.m_designator != nullptr && a.m_anchor != nullptr,
                view + " association must have a designator and an anchor",
                a.loc);
            int64_t element, character;
            ASR::Variable_t *anchor = ASRUtils::get_storage_designator_offset(
                a.m_anchor, element, character);
            require_with_loc_id(anchor != nullptr &&
                    placed.find(&anchor->base) != placed.end(),
                "asr.verify.common_block.association_anchor",
                view + " association anchor must designate a member or the "
                "variable of an earlier association, with constant subscripts",
                a.loc);
            ASR::Variable_t *designated = ASRUtils::get_storage_designator_offset(
                a.m_designator, element, character);
            require_with_loc_id(designated != nullptr &&
                    &designated->base == a.m_variable,
                "asr.verify.common_block.association_designator",
                view + " association designator must designate its variable, "
                "with constant subscripts", a.loc);
            check_placed(a.m_variable, "association");
            visit_expr(*a.m_designator);
            visit_expr(*a.m_anchor);
        }
        if (x.m_role == ASR::common_block_roleType::Tentative) {
            require_id(!initialized,
                "asr.verify.common_block.role",
                view + " is Tentative, but one of its variables has an "
                "initializer");
        } else if (x.m_role == ASR::common_block_roleType::Initialized) {
            require_id(initialized,
                "asr.verify.common_block.role",
                view + " is Initialized, but none of its variables has an "
                "initializer");
        }
    }

    void visit_CustomOperator(const CustomOperator_t& x) {
        require(x.m_name != nullptr,
            "CustomOperator::m_name cannot be nullptr");
        std::string cus_name = x.m_name;
        require(x.m_parent_symtab != nullptr,
            cus_name + "::m_parent_symtab cannot be nullptr");
        verify_specific_procedures("CustomOperator '" + cus_name + "'",
            x.m_procs, x.n_procs, x.base.base.loc);
    }

    void visit_Block(const Block_t& x) {
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_symtab != nullptr,
            "The AssociateBlock::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The AssociateBlock::m_symtab->parent is not the right parent");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "AssociateBlock::m_symtab->counter must be unique");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The X::m_symtab::asr_owner must point to X");
        require(ASRUtils::symbol_symtab(down_cast<symbol_t>(current_symtab->asr_owner)) == current_symtab,
            "The asr_owner invariant failed");
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        for (auto &a : x.m_symtab->get_scope()) {
            // The backends only declare the procedures of a BLOCK: the
            // procedures of its interface blocks and its external procedures.
            if (ASR::is_a<ASR::Function_t>(*a.second)) {
                bool implementation = ASRUtils::get_FunctionType(
                    *ASR::down_cast<ASR::Function_t>(a.second))->m_deftype ==
                        ASR::deftypeType::Implementation;
                if (implementation) {
                    // A pass can implement a local type's binding in its
                    // BLOCK scope, which also makes the local type visible.
                    bool bound_to_local_type = false;
                    for (auto &local : x.m_symtab->get_scope()) {
                        if (!ASR::is_a<ASR::Struct_t>(*local.second)) continue;
                        ASR::Struct_t *type =
                            ASR::down_cast<ASR::Struct_t>(local.second);
                        for (auto &member : type->m_symtab->get_scope()) {
                            if (!ASR::is_a<ASR::StructMethodDeclaration_t>(
                                    *member.second)) continue;
                            auto *binding =
                                ASR::down_cast<ASR::StructMethodDeclaration_t>(
                                    member.second);
                            if (binding->m_proc == a.second) {
                                bound_to_local_type = true;
                                break;
                            }
                        }
                        if (bound_to_local_type) break;
                    }
                    require_with_loc(bound_to_local_type,
                        "The procedure '" + a.first +
                        "' in the scope of a Block may have an implementation "
                        "only when bound to a type declared in that Block",
                        a.second->base.loc);
                }
            }
            this->visit_symbol(*a.second);
        }
        for (size_t i=0; i<x.n_body; i++) {
            visit_stmt(*x.m_body[i]);
        }
        current_symtab = parent_symtab;
    }

    void visit_Requirement(const Requirement_t& x) {
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_symtab != nullptr,
            "The Requirement::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The Requirement::m_symtab->parent is not the right parent");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "Requirement::m_symtab->counter must be unique");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The X::m_symtab::asr_owner must point to X");
        require(ASRUtils::symbol_symtab(down_cast<symbol_t>(current_symtab->asr_owner)) == current_symtab,
            "The asr_owner invariant failed");
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        for (auto &a : x.m_symtab->get_scope()) {
            this->visit_symbol(*a.second);
        }
        current_symtab = parent_symtab;
    }

    void visit_Template(const Template_t& x) {
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_symtab != nullptr,
            "The Requirement::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The Requirement::m_symtab->parent is not the right parent");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "Requirement::m_symtab->counter must be unique");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The X::m_symtab::asr_owner must point to X");
        require(ASRUtils::symbol_symtab(down_cast<symbol_t>(current_symtab->asr_owner)) == current_symtab,
            "The asr_owner invariant failed");
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        bool inside_template = _inside_template;
        _inside_template = true;
        for (auto &a : x.m_symtab->get_scope()) {
            this->visit_symbol(*a.second);
        }
        _inside_template = inside_template;
        current_symtab = parent_symtab;
    }

    void visit_BlockCall(const BlockCall_t& x) {
        require(x.m_m != nullptr, "Block call made to inexisting block");
        require(symtab_in_scope(current_symtab, x.m_m),
            "Block " + std::string(ASRUtils::symbol_name(x.m_m)) +
            " should resolve in current scope.");
        require_id(ASR::is_a<ASR::Block_t>(*x.m_m),
            "asr.verify.block_call.target_is_block",
            "BlockCall::m_m '" + std::string(ASRUtils::symbol_name(x.m_m)) +
            "' must be a block");
        SymbolTable *parent_symtab = current_symtab;
        ASR::Block_t* block = ASR::down_cast<ASR::Block_t>(x.m_m);
        current_symtab = block->m_symtab;
        for (size_t i=0; i<block->n_body; i++) {
            visit_stmt(*(block->m_body[i]));
        }
        current_symtab = parent_symtab;
    }

    void verify_unique_dependencies(char** m_dependencies,
        size_t n_dependencies, std::string m_name, const Location& loc) {
        // Check if any dependency is duplicated
        // in the dependency list of the function
        std::set<std::string> dependencies_set;
        for( size_t i = 0; i < n_dependencies; i++ ) {
            std::string found_dep = m_dependencies[i];
            require_with_loc(dependencies_set.find(found_dep) == dependencies_set.end(),
                    "Symbol " + found_dep + " is duplicated in the dependency "
                    "list of " + m_name, loc);
            dependencies_set.insert(found_dep);
        }
    }

    void visit_Module(const Module_t &x) {
        module_dependencies.clear();
        module_dependencies.reserve(x.n_dependencies);
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_symtab != nullptr,
            "The Module::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The Module::m_symtab->parent is not the right parent");
        require(ASRUtils::is_tu_scope(x.m_symtab->parent),
            "The Module::m_symtab's parent must be TranslationUnit");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "Module::m_symtab->counter must be unique");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The X::m_symtab::asr_owner must point to X");
        require(x.m_name, "Module name is required");
        require(ASRUtils::symbol_symtab(down_cast<symbol_t>(current_symtab->asr_owner)) == current_symtab,
            "The asr_owner invariant failed");
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        verify_global_init(x.m_global_init, x.m_symtab, "Module",
            x.base.base.loc);
        for (auto &a : x.m_symtab->get_scope()) {
            this->visit_symbol(*a.second);
        }

        verify_unique_dependencies(x.m_dependencies, x.n_dependencies,
                                   x.m_name, x.base.base.loc);

        for (size_t i=0; i < x.n_dependencies; i++) {
            require(x.m_dependencies[i] != nullptr,
                "A module dependency must not be a nullptr");
            require(std::string(x.m_dependencies[i]) != "",
                "A module dependency must not be an empty string");
            require(valid_module_dep_name(x.m_dependencies[i]),
                "A module dependency must be a valid string");
        }
        verify_separate_module_procedures(x, parent_symtab);
        for( auto& dep: module_dependencies ) {
            if( dep != x.m_name ) {
                require(present(x.m_dependencies, x.n_dependencies, dep),
                        "Module " + std::string(x.m_name) +
                        " dependencies must contain " + dep +
                        " because a function present in it is getting called in "
                        + std::string(x.m_name) + ".");
            }
        }
        current_symtab = parent_symtab;
    }

    // A submodule supplies the body of a procedure whose interface its
    // ancestor module published. Every caller compiled against that module
    // was checked against the published interface and against nothing else,
    // so the body has to match it.
    void verify_separate_module_procedures(const Module_t &x,
            SymbolTable *tu_scope) {
        if (!check_external || x.m_parent_module == nullptr) return;
        for (auto &item : x.m_symtab->get_scope()) {
            if (!ASR::is_a<ASR::Function_t>(*item.second)) continue;
            ASR::Function_t *impl =
                ASR::down_cast<ASR::Function_t>(item.second);
            if (ASRUtils::get_FunctionType(impl)->m_deftype !=
                    ASR::deftypeType::Implementation) {
                continue;
            }
            ASR::Function_t *declared = declared_module_interface(
                tu_scope, x.m_parent_module, item.first);
            if (declared == nullptr || declared == impl) continue;
            require_conforming(ASRUtils::interface_mismatch(
                    "Module procedure '" + std::string(impl->m_name) +
                    "' implementing the interface in module '" +
                    std::string(x.m_parent_module) + "'",
                    impl, declared, declared->n_args + 1, check_external),
                "asr.verify.module_procedure", x.base.base.loc);
        }
    }

    // Associating a procedure pointer fixes what every later call through it
    // is compiled against, so the procedure has to have the interface the
    // pointer was declared with.
    static bool contains_retained_result_storage(ASR::ttype_t *type) {
        if (!type) return false;
        class FindStorage : public BaseWalkVisitor<FindStorage> {
        public:
            bool found = false;
            void visit_TraitOwnerList(const TraitOwnerList_t &) { found = true; }
        } visitor;
        visitor.visit_ttype(*type);
        return visitor.found;
    }

    static bool same_designator(ASR::expr_t *left, ASR::expr_t *right) {
        if (!left || !right || left->type != right->type) return false;
        if (ASR::is_a<Var_t>(*left)) return same_variable(left, right);
        if (!ASR::is_a<StructInstanceMember_t>(*left)) return false;
        auto *l = ASR::down_cast<StructInstanceMember_t>(left);
        auto *r = ASR::down_cast<StructInstanceMember_t>(right);
        return l->m_m == r->m_m && same_designator(l->m_v, r->m_v);
    }

    static bool same_conformance_query(const TraitConforms_t &query,
            const TraitDiscover_t &discovery) {
        if (!same_designator(query.m_selector, discovery.m_selector) ||
                ASRUtils::symbol_get_past_external(query.m_contract) !=
                    ASRUtils::symbol_get_past_external(discovery.m_contract) ||
                query.n_witnesses != discovery.n_witnesses) return false;
        for (size_t i = 0; i < query.n_witnesses; i++) {
            if (ASRUtils::symbol_get_past_external(query.m_witnesses[i]) !=
                    ASRUtils::symbol_get_past_external(discovery.m_witnesses[i])) return false;
        }
        return true;
    }

    // A trait guard's block, whose associate name `variable` is bound to
    // `discovery`, is entered only from an IF whose condition requires the
    // conformance that `discovery` uses.
    bool guarded_trait_discovery(const Variable_t &variable,
            const TraitDiscover_t &discovery) {
        auto *scope = variable.m_parent_symtab;
        auto *block = scope ? scope->asr_owner : nullptr;
        auto *parent = scope ? scope->parent : nullptr;
        auto *owner = parent ? parent->asr_owner : nullptr;
        if (!block || !owner || !ASR::is_a<symbol_t>(*owner)) return false;
        auto *symbol = ASR::down_cast<symbol_t>(owner);
        stmt_t **body = nullptr;
        size_t n = 0;
        if (ASR::is_a<Block_t>(*symbol)) {
            body = ASR::down_cast<Block_t>(symbol)->m_body;
            n = ASR::down_cast<Block_t>(symbol)->n_body;
        } else if (ASR::is_a<AssociateBlock_t>(*symbol)) {
            body = ASR::down_cast<AssociateBlock_t>(symbol)->m_body;
            n = ASR::down_cast<AssociateBlock_t>(symbol)->n_body;
        } else if (ASR::is_a<Function_t>(*symbol)) {
            body = ASR::down_cast<Function_t>(symbol)->m_body;
            n = ASR::down_cast<Function_t>(symbol)->n_body;
        } else if (ASR::is_a<Program_t>(*symbol)) {
            body = ASR::down_cast<Program_t>(symbol)->m_body;
            n = ASR::down_cast<Program_t>(symbol)->n_body;
        }
        class FindGuard : public BaseWalkVisitor<FindGuard> {
        public:
            asr_t *block;
            const TraitDiscover_t &discovery;
            bool found = false;
            FindGuard(asr_t *block, const TraitDiscover_t &discovery)
                : block(block), discovery(discovery) {}
            void visit_If(const If_t &x) {
                if (x.n_body == 1 && ASR::is_a<BlockCall_t>(*x.m_body[0]) &&
                        (asr_t*)ASR::down_cast<BlockCall_t>(x.m_body[0])->m_m == block) {
                    expr_t *test = x.m_test;
                    while (ASR::is_a<LogicalBinOp_t>(*test) &&
                            ASR::down_cast<LogicalBinOp_t>(test)->m_op ==
                                logicalbinopType::And) {
                        test = ASR::down_cast<LogicalBinOp_t>(test)->m_left;
                    }
                    found |= ASR::is_a<TraitConforms_t>(*test) && same_conformance_query(
                        *ASR::down_cast<TraitConforms_t>(test), discovery);
                }
                BaseWalkVisitor<FindGuard>::visit_If(x);
            }
        } find(block, discovery);
        for (size_t i = 0; i < n && !find.found; i++) find.visit_stmt(*body[i]);
        return find.found;
    }

    bool guarded_data_association(const Variable_t &variable, const Cast_t &cast) {
        auto *scope = variable.m_parent_symtab;
        auto *parent = scope ? scope->parent : nullptr;
        auto *owner = parent ? parent->asr_owner : nullptr;
        if (!owner || !ASR::is_a<symbol_t>(*owner)) return false;
        stmt_t **body = nullptr;
        size_t n = 0;
        auto *symbol = ASR::down_cast<symbol_t>(owner);
        if (ASR::is_a<Block_t>(*symbol)) {
            auto *block = ASR::down_cast<Block_t>(symbol);
            body = block->m_body; n = block->n_body;
        } else if (ASR::is_a<AssociateBlock_t>(*symbol)) {
            auto *block = ASR::down_cast<AssociateBlock_t>(symbol);
            body = block->m_body; n = block->n_body;
        }
        if (!cast.m_dest || !ASR::is_a<Var_t>(*cast.m_dest) ||
                ASR::down_cast<Var_t>(cast.m_dest)->m_v != &variable.base) return false;
        for (size_t i = 0; i < n; i++) {
            if (!ASR::is_a<SelectType_t>(*body[i])) continue;
            auto *selection = ASR::down_cast<SelectType_t>(body[i]);
            if (!same_variable(selection->m_selector, cast.m_arg)) continue;
            for (size_t j = 0; j < selection->n_body; j++) {
                auto *guard = selection->m_body[j];
                symbol_t *declaration = nullptr;
                stmt_t **statements = nullptr;
                size_t count = 0;
                if (ASR::is_a<TypeStmtName_t>(*guard) &&
                        cast.m_kind == cast_kindType::ClassToStruct) {
                    auto *g = ASR::down_cast<TypeStmtName_t>(guard);
                    declaration = g->m_sym; statements = g->m_body; count = g->n_body;
                } else if (ASR::is_a<ClassStmt_t>(*guard) &&
                        cast.m_kind == cast_kindType::ClassToClass) {
                    auto *g = ASR::down_cast<ClassStmt_t>(guard);
                    declaration = g->m_sym; statements = g->m_body; count = g->n_body;
                }
                if (count == 1 && statements && ASR::is_a<BlockCall_t>(*statements[0]) &&
                        (asr_t*)ASR::down_cast<BlockCall_t>(statements[0])->m_m == scope->asr_owner &&
                        ASRUtils::symbol_get_past_external(declaration) ==
                            ASRUtils::symbol_get_past_external(variable.m_type_declaration)) return true;
            }
        }
        return false;
    }

    void visit_Associate(const Associate_t &x) {
        BaseWalkVisitor<VerifyVisitor>::visit_Associate(x);
        if (!check_external || x.m_target == nullptr || x.m_value == nullptr) {
            return;
        }
        if (ASR::is_a<Var_t>(*x.m_target) &&
                ASRUtils::EXPR2VAR(x.m_target)->m_storage == storage_typeType::Association) {
            auto *variable = ASRUtils::EXPR2VAR(x.m_target);
            require_id(variable->m_parent_symtab == current_symtab &&
                    ASRUtils::association_value(*variable) == x.m_value,
                "asr.verify.association.binding",
                "A data association must be bound exactly once in its own construct");
            require_id(ASRUtils::types_equal(variable->m_type,
                    typed_expr_type(x.m_value), x.m_target, x.m_value),
                "asr.verify.association.type",
                "A data association must have the explicit type of its view");
            if (ASR::is_a<Cast_t>(*x.m_value)) {
                require_id(guarded_data_association(*variable,
                        *ASR::down_cast<Cast_t>(x.m_value)),
                    "asr.verify.association.guarded_type",
                    "A narrowed data association requires its matching nominal SELECT TYPE guard");
            } else {
                require_id(ASR::is_a<TraitProject_t>(*x.m_value) ||
                        ASR::is_a<TraitInspect_t>(*x.m_value) ||
                        ASR::is_a<TraitDiscover_t>(*x.m_value) ||
                        ASRUtils::association_variable(x.m_value),
                    "asr.verify.association.source",
                    "A data association must preserve a captured or explicitly inspected view");
                if (ASR::is_a<TraitDiscover_t>(*x.m_value)) {
                    require_id(guarded_trait_discovery(*variable,
                            *ASR::down_cast<TraitDiscover_t>(x.m_value)),
                        "asr.verify.association.guarded_conformance",
                        "A discovered trait view requires its matching conformance query");
                }
            }
            return;
        }
        ASR::ttype_t *target = typed_expr_type(x.m_target);
        ASR::ttype_t *value = typed_expr_type(x.m_value);
        if (target == nullptr || value == nullptr) return;
        require_id(!contains_retained_result_storage(target) &&
                !contains_retained_result_storage(value),
            "asr.verify.trait_results.no_copy",
            "Retained-result storage cannot be copied or associated");
        require_id(!ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(target)) &&
                !ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(value)),
            "asr.verify.trait_owner.explicit_protocol",
            "An association cannot create another owner or an untracked borrowed trait header");
        // A target that is a section of a pointer gives the bounds of the
        // pointer, with the form recorded in `m_form` (F2018 10.2.2).
        bool pointer_section = false;
        if (ASR::is_a<ASR::ArraySection_t>(*x.m_target)) {
            ASR::ttype_t *pointer_type = typed_expr_type(
                ASR::down_cast<ASR::ArraySection_t>(x.m_target)->m_v);
            pointer_section = pointer_type != nullptr && ASRUtils::is_pointer(pointer_type);
        }
        require_with_loc_id(pointer_section ==
                (x.m_form != ASR::pointer_bounds_formType::NoPointerBounds),
            "asr.verify.associate.pointer_bounds_form",
            "Associate::m_form: an association has pointer bounds if and only "
            "if its target is a section of a pointer", x.base.base.loc);
        if (pointer_section) {
            // A bounds-spec gives only the lower bounds, the upper ones
            // follow from the data target; a bounds-remapping-list gives
            // both. Neither has a stride.
            bool bounds_spec = x.m_form == ASR::pointer_bounds_formType::PointerBoundsSpec;
            ASR::ArraySection_t *section = ASR::down_cast<ASR::ArraySection_t>(x.m_target);
            for (size_t i = 0; i < section->n_args; i++) {
                require_with_loc_id(section->m_args[i].m_left != nullptr &&
                        (section->m_args[i].m_right == nullptr) == bounds_spec &&
                        section->m_args[i].m_step == nullptr,
                    "asr.verify.associate.pointer_bounds_present",
                    "Associate::m_target: a pointer bounds-spec must give the "
                    "lower bound of every dimension and a bounds-remapping-list "
                    "the lower and the upper bound, and neither a stride",
                    x.base.base.loc);
                // F2018 R1035 and R1036
                ASR::expr_t *bounds[2] = {section->m_args[i].m_left,
                    section->m_args[i].m_right};
                for (ASR::expr_t *bound : bounds) {
                    ASR::ttype_t *bound_type = typed_expr_type(bound);
                    if (bound_type == nullptr) continue;
                    require_with_loc_id(!ASRUtils::is_array(bound_type) &&
                            ASRUtils::is_integer(*bound_type),
                        "asr.verify.associate.pointer_bounds_type",
                        "Associate::m_target: a pointer bound must be a "
                        "scalar integer expression", x.base.base.loc);
                }
            }
            require_with_loc_id(!ASR::is_a<ASR::PointerNullConstant_t>(*x.m_value),
                "asr.verify.associate.pointer_bounds_null_target",
                "Associate::m_value: the data target of a pointer with "
                "bounds cannot be null()", x.base.base.loc);
            size_t value_rank = ASRUtils::extract_n_dims_from_ttype(value);
            if (bounds_spec) {
                require_with_loc_id(value_rank == section->n_args,
                    "asr.verify.associate.pointer_bounds_spec_rank",
                    "Associate::m_value: the data target of a pointer "
                    "bounds-spec must have the rank of the pointer",
                    x.base.base.loc);
            } else {
                // Whether a data target of rank greater than one is simply
                // contiguous (F2018 10.2.2.3) is checked by the frontend.
                require_with_loc_id(value_rank >= 1,
                    "asr.verify.associate.pointer_bounds_remapping_target",
                    "Associate::m_value: the data target of a pointer "
                    "bounds-remapping-list must be an array", x.base.base.loc);
            }
            // The data target is an array with the physical type of the
            // section of the pointer (see make_Associate_t_util), so the
            // backend reads its address and shape from its descriptor.
            require_with_loc_id(ASRUtils::extract_physical_type(value) ==
                    ASR::array_physical_typeType::DescriptorArray,
                "asr.verify.associate.pointer_bounds_descriptor_target",
                "Associate::m_value: the data target of a pointer with "
                "bounds must be a descriptor array", x.base.base.loc);
        } else if (!ASR::is_a<ASR::PointerNullConstant_t>(*x.m_value) &&
                ASRUtils::is_array(target) && ASRUtils::is_array(value) &&
                !ASRUtils::is_assumed_rank_array(target) &&
                !ASRUtils::is_assumed_rank_array(value)) {
            require_with_loc_id(
                ASRUtils::extract_n_dims_from_ttype(target) ==
                    ASRUtils::extract_n_dims_from_ttype(value),
                "asr.verify.associate.rank_mismatch",
                "Associate: without pointer bounds remapping, array target "
                "and value must have the same rank",
                x.base.base.loc);
        }
        verify_procedure_interface(value, target,
            "Procedure pointer association", x.base.base.loc);
    }

    // A SELECT TYPE selector must be polymorphic, each TYPE IS / CLASS IS
    // guard must name a derived type compatible with the selector's declared
    // type, and more-specific CLASS IS guards must precede matching ancestors
    // (F2018 11.1.11.3).
    void visit_SelectType(const SelectType_t &x) {
        BaseWalkVisitor<VerifyVisitor>::visit_SelectType(x);
        if (!check_external || x.m_selector == nullptr) return;
        ASR::ttype_t *selector_type = typed_expr_type(x.m_selector);
        require_id(selector_type != nullptr &&
                ASRUtils::is_class_type(ASRUtils::extract_type(selector_type)),
            "asr.verify.select_type.polymorphic",
            "SELECT TYPE selector must be polymorphic");
        for (size_t i = 0; i < x.n_body; i++) {
            ASR::symbol_t *guard = nullptr;
            if (ASR::is_a<ASR::TypeStmtName_t>(*x.m_body[i])) {
                guard = ASR::down_cast<ASR::TypeStmtName_t>(x.m_body[i])->m_sym;
            } else if (ASR::is_a<ASR::ClassStmt_t>(*x.m_body[i])) {
                guard = ASR::down_cast<ASR::ClassStmt_t>(x.m_body[i])->m_sym;
            }
            if (guard == nullptr) continue;
            ASR::symbol_t *concrete = ASRUtils::symbol_get_past_external(guard);
            require_id(concrete != nullptr && ASR::is_a<ASR::Struct_t>(*concrete),
                "asr.verify.select_type.concrete_guard",
                "A type guard must name a derived type");
            require_id(
                dynamic_type_is_compatible(guard, x.m_selector),
                "asr.verify.select_type.guard_extends_selector",
                "The type guard '" +
                std::string(ASRUtils::symbol_name(guard)) +
                "' does not extend the declared type of the selector");
            if (ASR::is_a<ASR::ClassStmt_t>(*x.m_body[i])) {
                for (size_t j = i + 1; j < x.n_body; j++) {
                    if (!ASR::is_a<ASR::ClassStmt_t>(*x.m_body[j])) continue;
                    ASR::symbol_t *later = ASRUtils::symbol_get_past_external(
                        ASR::down_cast<ASR::ClassStmt_t>(x.m_body[j])->m_sym);
                    require_id(later == nullptr || !ASR::is_a<ASR::Struct_t>(*later) ||
                            !struct_is_or_extends(ASR::down_cast<ASR::Struct_t>(later),
                                ASR::down_cast<ASR::Struct_t>(concrete)),
                        "asr.verify.select_type.specificity",
                        "More-specific CLASS IS guards must precede matching ancestors");
                }
            }
        }
    }

    // The derived type of a value or variable designated by `e`, or nullptr
    // when it is not known from `e` alone.
    static ASR::Struct_t* designator_struct(ASR::expr_t *e) {
        while (e != nullptr) {
            if (ASR::is_a<ASR::ArrayItem_t>(*e)) {
                e = ASR::down_cast<ASR::ArrayItem_t>(e)->m_v;
            } else if (ASR::is_a<ASR::ArraySection_t>(*e)) {
                e = ASR::down_cast<ASR::ArraySection_t>(e)->m_v;
            } else if (ASR::is_a<ASR::ArrayPhysicalCast_t>(*e)) {
                e = ASR::down_cast<ASR::ArrayPhysicalCast_t>(e)->m_arg;
            } else {
                break;
            }
        }
        if (e != nullptr && ASR::is_a<ASR::StructConstructor_t>(*e)) {
            ASR::symbol_t *sym = ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::StructConstructor_t>(e)->m_dt_sym);
            return (sym != nullptr && ASR::is_a<ASR::Struct_t>(*sym))
                ? ASR::down_cast<ASR::Struct_t>(sym) : nullptr;
        }
        return declared_struct(e);
    }

    // Intrinsic assignment copies a value of a derived type only into a
    // variable of the same type, unless the variable is polymorphic. A value
    // stored into a variable of another type is read with that type's
    // layout.
    void verify_struct_assignment(const Assignment_t &x,
            ASR::ttype_t *target_type, ASR::ttype_t *value_type) {
        ASR::ttype_t *value_elem = ASRUtils::type_get_past_array(
            ASRUtils::type_get_past_allocatable_pointer(value_type));
        ASR::ttype_t *target_elem = ASRUtils::type_get_past_array(
            ASRUtils::type_get_past_allocatable_pointer(target_type));
        if (!ASR::is_a<ASR::StructType_t>(*value_elem)
                || ASRUtils::is_class_type(value_elem)) {
            return;
        }
        if (!ASR::is_a<ASR::StructType_t>(*target_elem)) {
            require_with_loc_id(false,
                "asr.verify.assignment.struct_value_matches_target",
                "Assignment of a derived-type value to a target of type " +
                    ASRUtils::get_type_code(target_type),
                x.m_value->base.loc);
            return;
        }
        if (ASRUtils::is_class_type(target_elem)) {
            return;
        }
        ASR::Struct_t *target_struct = designator_struct(x.m_target);
        ASR::Struct_t *value_struct = designator_struct(x.m_value);
        if (target_struct == nullptr || value_struct == nullptr
                || target_struct == value_struct) {
            return;
        }
        // Two sequence or BIND(C) types of the same name and components are
        // the same type.
        bool same_type = std::string(target_struct->m_name) == value_struct->m_name
            && ASRUtils::is_derived_type_similar(target_struct, value_struct);
        require_with_loc_id(same_type,
            "asr.verify.assignment.struct_value_matches_target",
            "Assignment of a value of derived type '" +
                std::string(value_struct->m_name) +
                "' to a target of derived type '" +
                std::string(target_struct->m_name) + "'",
            x.m_value->base.loc);
    }

    void visit_Assignment(const Assignment_t& x) {
        ASR::expr_t* target = x.m_target;
        auto *association = ASRUtils::association_variable(target);
        require_id(!association || association->m_intent != intentType::In,
            "asr.verify.association.definable",
            "A read-only construct association cannot appear in a variable definition context");
        if( ASR::is_a<ASR::Var_t>(*target) ) {
            ASR::Var_t* target_Var = ASR::down_cast<ASR::Var_t>(target);
            bool is_target_const = false;
            ASR::ttype_t* target_type = nullptr;
            ASR::symbol_t* target_sym = ASRUtils::symbol_get_past_external(target_Var->m_v);
            if( target_sym && ASR::is_a<ASR::Variable_t>(*target_sym) ) {
                ASR::Variable_t* var = ASR::down_cast<ASR::Variable_t>(target_sym);
                require(var->m_intent != ASR::intentType::In
                        || ASRUtils::is_pointer(var->m_type),
                    "Assignment target `"
                    + std::string(var->m_name) + "` with intent `IN` not allowed");
                target_type = var->m_type;
                is_target_const = var->m_storage == ASR::storage_typeType::Parameter;
            }
            if( is_target_const ) {
                std::string variable_name = ASRUtils::symbol_name(target_Var->m_v);
                require(const_assigned.find(std::make_pair(current_symtab->counter,
                    variable_name)) == const_assigned.end(),
                    "Assignment target with " + ASRUtils::type_to_str_python_expr(target_type, target)
                    + " cannot be re-assigned.");
                const_assigned.insert(std::make_pair(current_symtab->counter, variable_name));
            }
        }
        // A defined assignment is lowered to a call in `m_overloaded`, so its
        // target and value types are unrelated by design.
        ASR::ttype_t *assign_target_type = typed_expr_type(x.m_target);
        ASR::ttype_t *assign_value_type = typed_expr_type(x.m_value);
        require_id(!contains_retained_result_storage(assign_target_type) &&
                !contains_retained_result_storage(assign_value_type),
            "asr.verify.trait_results.no_copy",
            "Retained-result storage cannot be copied or associated");
        bool trait_result_capture = false;
        if (ASRUtils::is_trait_owner(assign_target_type) && x.m_move_allocation &&
                !x.m_realloc_lhs && !x.m_overloaded &&
                ASR::is_a<Var_t>(*x.m_target) &&
                ASR::is_a<FunctionCall_t>(*x.m_value) &&
                ASRUtils::is_trait_owner(assign_value_type)) {
            auto *variable = ASRUtils::EXPR2VAR(x.m_target);
            auto *scope = variable->m_parent_symtab;
            auto *owner = scope && scope->asr_owner &&
                ASR::is_a<symbol_t>(*scope->asr_owner)
                    ? ASR::down_cast<symbol_t>(scope->asr_owner) : nullptr;
            trait_result_capture = scope == current_symtab &&
                variable->m_intent == intentType::Local &&
                variable->m_storage == storage_typeType::Default && owner &&
                (ASR::is_a<Block_t>(*owner) || ASR::is_a<AssociateBlock_t>(*owner));
            require_id(!trait_result_capture || (!variable->m_target_attr &&
                    !ASRUtils::expr_references_symbol(x.m_value, &variable->base)),
                "asr.verify.trait_result.capture_nonalias",
                "A result capture slot must not be targetable or referenced by its producing call");
        }
        // A move leaves the source unallocated: the allocation keeps a
        // single owner and is neither copied nor finalized. A host owner is
        // lent to its internal procedures by moving it into a module owner
        // and back, and a function result returned through a dummy moves
        // from the temporary that the call defines.
        bool trait_owner_transfer = false;
        if (ASRUtils::is_trait_owner(assign_target_type) && x.m_move_allocation &&
                !x.m_realloc_lhs && !x.m_overloaded &&
                ASR::is_a<Var_t>(*x.m_target) && ASR::is_a<Var_t>(*x.m_value) &&
                ASRUtils::is_trait_owner(assign_value_type)) {
            auto *target = ASRUtils::get_variable_from_symbol(
                ASR::down_cast<Var_t>(x.m_target)->m_v);
            auto *source = ASRUtils::get_variable_from_symbol(
                ASR::down_cast<Var_t>(x.m_value)->m_v);
            trait_owner_transfer = target && source && target != source &&
                ASRUtils::trait_contracts_equal(assign_target_type, assign_value_type);
        } else if (ASRUtils::is_trait_array_owner(assign_target_type) &&
                x.m_move_allocation && !x.m_overloaded &&
                ASRUtils::is_trait_array_owner(assign_value_type)) {
            trait_owner_transfer = ASRUtils::trait_contracts_equal(
                assign_target_type, assign_value_type);
        }
        require_id(!assign_target_type || !ASR::is_a<TraitObjectType_t>(
                *ASRUtils::extract_type(assign_target_type)) || trait_result_capture ||
                trait_owner_transfer,
            "asr.verify.trait_owner.value_copy",
            "Trait assignment requires value-copy semantics; only scoped function-result capture "
            "and owner-to-owner transfer can move ownership");
        if (!diagnostics.has_error() && x.m_overloaded == nullptr
                && assign_target_type && assign_value_type
                && !is_procedure_type(assign_target_type)
                && !is_procedure_type(assign_value_type)
                && !is_struct_like_type(assign_target_type)
                && !is_struct_like_type(assign_value_type)) {
            require_with_loc_id(
                ASRUtils::check_equal_type(
                    assign_target_type, assign_value_type,
                    type_context(x.m_target), type_context(x.m_value)),
                "asr.verify.assignment.value_type_matches_target",
                "Assignment value type " +
                    ASRUtils::get_type_code(assign_value_type) +
                    " does not match target type " +
                    ASRUtils::get_type_code(assign_target_type),
                x.m_value->base.loc);
        }
        // The types of a move assignment are checked with its operands below.
        if (check_external && !diagnostics.has_error() && x.m_overloaded == nullptr
                && !x.m_move_allocation
                && assign_target_type && assign_value_type) {
            verify_struct_assignment(x, assign_target_type, assign_value_type);
        }
        // it's possible that the target is an external symbol, and during
        // initial deserialization pass, so we don't do the below verification
        if ( check_external && x.m_realloc_lhs ) {
            ASR::expr_t* a_target = x.m_target;
            bool is_allocatable = ASRUtils::is_allocatable(a_target);
            if ( !is_allocatable && ASR::is_a<ASR::ArrayPhysicalCast_t>(*a_target) ) {
                is_allocatable = ASRUtils::is_allocatable(
                    ASRUtils::get_past_array_physical_cast(a_target));
            }
            if ( ASR::is_a<ASR::StructInstanceMember_t>(*a_target) ) {
                ASR::StructInstanceMember_t* a_target_struct = ASR::down_cast<ASR::StructInstanceMember_t>(a_target);
                is_allocatable |= ASRUtils::is_allocatable(a_target_struct->m_v);
            }
            require_id(is_allocatable,
                "asr.verify.assignment.realloc_lhs_requires_allocatable",
                "Reallocation of non allocatable variable is not allowed");
        }
        require_id(!x.m_new_target || (!x.m_move_allocation &&
                x.m_overloaded == nullptr),
            "asr.verify.assignment.new_target_is_copied",
            "An assignment that defines a new target copies the value: it "
            "is neither a move assignment nor a defined assignment");
        require_id(!x.m_new_allocation || (!x.m_new_target &&
                !x.m_move_allocation && x.m_overloaded == nullptr),
            "asr.verify.assignment.new_allocation_is_intrinsic",
            "An assignment to a target allocated for it is an intrinsic "
            "assignment: it is neither a move, a defined assignment, nor "
            "the definition of a new target");
        require_id(!x.m_new_allocation ||
                ASRUtils::is_allocatable(ASRUtils::expr_type(x.m_target)),
            "asr.verify.assignment.new_allocation_is_allocatable",
            "An assignment to a target allocated for it requires an "
            "allocatable target");
        if (x.m_move_allocation && !trait_result_capture && !trait_owner_transfer) {
            require_id(ASRUtils::is_move_allocation_pair(x.m_target, x.m_value),
                "asr.verify.assignment.move_allocatable_operands",
                "Move assignment target and value must both be allocatable "
                "arrays, or both be allocatable noncharacter scalars with a "
                "target type compatible with the value");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_Assignment(x);
    }

    void visit_ReAlloc(const ReAlloc_t &x) {
        require_id(x.n_args == 1,
            "asr.verify.realloc.one_object",
            "ReAlloc must reallocate exactly one object");
        ASR::ttype_t* shape_differs_type = ASRUtils::expr_type(x.m_shape_differs);
        require_id(shape_differs_type != nullptr &&
                ASR::is_a<ASR::Logical_t>(*shape_differs_type),
            "asr.verify.realloc.shape_differs_type",
            "ReAlloc::m_shape_differs must be a scalar logical");
        for (size_t i = 0; i < x.n_args; i++) {
            reject_implicit_trait_storage(x.m_args[i].m_a, x.base.base.loc);
        }
        BaseWalkVisitor<VerifyVisitor>::visit_ReAlloc(x);
    }

    void visit_StructMethodDeclaration(const StructMethodDeclaration_t &x) {
        require(x.m_name != nullptr,
            "The StructMethodDeclaration::m_name cannot be nullptr");
        require(x.m_proc != nullptr,
            "The StructMethodDeclaration::m_proc cannot be nullptr");
        require(x.m_proc_name != nullptr,
            "The StructMethodDeclaration::m_proc_name cannot be nullptr");

        SymbolTable *symtab = x.m_parent_symtab;
        require(symtab != nullptr,
            "StructMethodDeclaration::m_parent_symtab cannot be nullptr");
        require(symtab->get_symbol(std::string(x.m_name)) != nullptr,
            "StructMethodDeclaration '" + std::string(x.m_name) + "' not found in parent_symtab symbol table");
        symbol_t *symtab_sym = symtab->get_symbol(std::string(x.m_name));
        const symbol_t *current_sym = &x.base;
        require(symtab_sym == current_sym,
            "StructMethodDeclaration's parent symbol table does not point to it");
        require(id_symtab_map.find(symtab->counter) != id_symtab_map.end(),
            "StructMethodDeclaration::m_parent_symtab must be present in the ASR ("
                + std::string(x.m_name) + ")");

        // A binding names a procedure. It may name it through an
        // ExternalSymbol, and a generic binding names a GenericProcedure
        // whose specifics carry the signatures, so only a Function has an
        // argument list to look at here.
        ASR::symbol_t *proc_sym = check_external
            ? ASRUtils::symbol_get_past_external(x.m_proc) : x.m_proc;
        require_id(proc_sym != nullptr &&
                (ASR::is_a<ASR::Function_t>(*proc_sym) ||
                 ASR::is_a<ASR::GenericProcedure_t>(*proc_sym) ||
                 ASR::is_a<ASR::StructMethodDeclaration_t>(*proc_sym) ||
                 ASR::is_a<ASR::ExternalSymbol_t>(*proc_sym)),
            "asr.verify.struct_method.proc_is_procedure",
            "StructMethodDeclaration::m_proc of '" + std::string(x.m_name) +
            "' must be a procedure, not " +
            ASRUtils::symbol_type_name(*x.m_proc));
        if (!ASR::is_a<ASR::Function_t>(*proc_sym)) {
            return;
        }
        ASR::Function_t* x_m_proc = ASR::down_cast<ASR::Function_t>(proc_sym);
        if( x.m_self_argument ) {
            bool arg_found = false;
            std::string self_arg_name = std::string(x.m_self_argument);
            for( size_t i = 0; i < x_m_proc->n_args; i++ ) {
                std::string arg_name = std::string(ASRUtils::symbol_name(
                    ASR::down_cast<ASR::Var_t>(x_m_proc->m_args[i])->m_v));
                if( self_arg_name == arg_name ) {
                    arg_found = true;
                    break ;
                }
            }
            require(arg_found, self_arg_name + " must be present in " +
                    std::string(x.m_name) + " procedures.");
        }
        verify_binding_override(x, x_m_proc);
        if (!check_external) return;
        if (auto *erasure = ASRUtils::member_slot_entry(x)) {
            auto *generic = ASRUtils::member_slot_generic_binding(x);
            std::vector<ASR::ttype_t*> members;
            for (size_t i = 0; i < erasure->n_parameters; i++) {
                members.push_back(erasure->m_parameters[i].m_member);
            }
            require_id(generic && generic->m_is_nopass == x.m_is_nopass &&
                    !x.m_is_deferred && ASRUtils::member_slot_binding_name(generic->m_name,
                        ASRUtils::binding_member_index(*generic, members.data(),
                            members.size())) ==
                        x.m_name &&
                    (generic->m_self_argument == nullptr) == (x.m_self_argument == nullptr) &&
                    (!x.m_self_argument ||
                        std::string(generic->m_self_argument) == x.m_self_argument),
                "asr.verify.struct_method.member_slot",
                "A member slot must bind the member entry of its type's generic binding "
                "for the member tuple its name designates");
        }
        if (ASRUtils::open_slot_entry(x)) {
            auto *generic = ASRUtils::open_slot_generic_binding(x);
            require_id(generic && generic->m_is_nopass == x.m_is_nopass && !x.m_is_deferred &&
                    (generic->m_self_argument == nullptr) == (x.m_self_argument == nullptr) &&
                    (!x.m_self_argument ||
                        std::string(generic->m_self_argument) == x.m_self_argument),
                "asr.verify.struct_method.open_slot",
                "An open slot must bind the erased entry of a generic binding of its type "
                "whose type parameters are each constrained by one protocol trait");
        }
        require_id(x.m_dispatch_proc ||
                !ASRUtils::sealed_override_needs_adapter(x, x_m_proc),
            "asr.verify.struct_method.dispatch_required",
            "A sealed nonpolymorphic override requires an inherited-slot dispatch adapter");
        if (x.m_dispatch_proc) {
            auto *dispatch = ASRUtils::symbol_get_past_external(x.m_dispatch_proc);
            require_id(dispatch && ASR::is_a<ASR::Function_t>(*dispatch) &&
                    symtab_in_scope(symtab, x.m_dispatch_proc),
                "asr.verify.struct_method.dispatch_procedure",
                "A dispatch adapter must be an in-scope function");
            auto *adapter = ASR::down_cast<ASR::Function_t>(dispatch);
            require_id(adapter->m_symtab && adapter->m_symtab->parent == symtab->parent &&
                    adapter->m_access == ASR::accessType::Private,
                "asr.verify.struct_method.dispatch_owner",
                "A dispatch adapter must be private to its type's defining scope");
            require_conforming(ASRUtils::sealed_dispatch_adapter_mismatch(
                    x, *x_m_proc, *adapter),
                "asr.verify.struct_method.dispatch", x.base.base.loc);
        }
    }

    void visit_trait_requirement(const trait_requirement_t &x) {
        auto check = [&](bool condition, const std::string &code,
                const std::string &message) {
            ASRUtils::require_impl(condition, code, message, x.loc, diagnostics);
        };
        check(x.m_member && x.m_procedure,
            "asr.verify.trait_requirement.symbols_required",
            "trait requirement member and procedure must be present");
        check(x.n_evidence == 0 || x.m_evidence != nullptr,
            "asr.verify.trait_requirement.symbols_required",
            "trait requirement evidence must be present");
        for (size_t i = 0; x.m_evidence && i < x.n_evidence; i++) {
            check(x.m_evidence[i].m_constraint && x.m_evidence[i].m_implementation,
                "asr.verify.trait_requirement.symbols_required",
                "trait requirement evidence constraint and implementation must be present");
        }
        if (!check_external) return;
        ASR::symbol_t *member = check_external
            ? ASRUtils::symbol_get_past_external(x.m_member) : x.m_member;
        ASR::symbol_t *procedure = check_external
            ? ASRUtils::symbol_get_past_external(x.m_procedure) : x.m_procedure;
        // A generic message is the Template of its Function.
        ASR::Function_t *message_fn = member ? ASRUtils::trait_method_function(member) : nullptr;
        ASR::Template_t *message = message_fn ? ASRUtils::trait_method_template(*message_fn)
            : nullptr;
        check(member != nullptr && (ASR::is_a<ASR::Function_t>(*member) ||
                (message && member == &message->base)),
            "asr.verify.trait_requirement.member_is_function",
            "A trait requirement member must be a Function, not " +
                std::string(x.m_member ? ASRUtils::symbol_type_name(*x.m_member) : "<null>"));
        if (member && message) member = &message_fn->base;
        if (member && ASR::is_a<ASR::Function_t>(*member)) {
            ASR::Function_t *member_fn = ASR::down_cast<ASR::Function_t>(member);
            check(member_fn->m_function_signature != nullptr &&
                    ASR::is_a<ASR::FunctionType_t>(*member_fn->m_function_signature),
                "asr.verify.trait_requirement.member_signature_required",
                "A trait requirement member must have a function signature");
            check(member_fn->n_body == 0,
                "asr.verify.trait_requirement.member_is_abstract",
                "A trait requirement member must be abstract");
            check(ASRUtils::get_FunctionType(*member_fn)->m_deftype == ASR::deftypeType::Interface,
                "asr.verify.trait_requirement.member_is_interface",
                "A trait requirement member must be an interface procedure");
        }
        if (message) {
            // A generic requirement and its specializations are checked
            // against each other by their constraint.
            check(procedure != nullptr && (ASR::is_a<ASR::Template_t>(*procedure) ||
                    ASR::is_a<ASR::Function_t>(*procedure)),
                "asr.verify.trait_requirement.procedure_is_function",
                "A generic trait method requirement must be a generic requirement "
                    "or one of its specializations, not " +
                    std::string(x.m_procedure ? ASRUtils::symbol_type_name(*x.m_procedure)
                        : "<null>"));
            return;
        }
        check(procedure != nullptr && ASR::is_a<ASR::Function_t>(*procedure),
            "asr.verify.trait_requirement.procedure_is_function",
            "A trait requirement procedure must be a Function, not " +
                std::string(x.m_procedure ? ASRUtils::symbol_type_name(*x.m_procedure) : "<null>"));
        if (procedure) {
            ASR::Function_t *proc_fn = ASR::down_cast<ASR::Function_t>(procedure);
            check(proc_fn->m_function_signature != nullptr &&
                    ASR::is_a<ASR::FunctionType_t>(*proc_fn->m_function_signature),
                "asr.verify.trait_requirement.procedure_signature_required",
                "A trait requirement procedure must have a function signature");
            check(proc_fn->n_body == 0,
                "asr.verify.trait_requirement.procedure_is_abstract",
                "A trait requirement procedure must be abstract");
            check(ASRUtils::get_FunctionType(*proc_fn)->m_deftype == ASR::deftypeType::Interface,
                "asr.verify.trait_requirement.procedure_is_interface",
                "A trait requirement procedure must be an interface procedure");
            if (member && ASRUtils::trait_member_operation(member)) {
                // An initializer or operator requirement has no receiver; the
                // binder stands for `itself`.
                ASR::Function_t *member_fn = ASR::down_cast<ASR::Function_t>(member);
                check(proc_fn->n_args == member_fn->n_args &&
                        bool(proc_fn->m_return_var) == bool(member_fn->m_return_var),
                    "asr.verify.trait_requirement.operation_signature",
                    "An initializer or operator requirement has its member's arguments");
                check(ASRUtils::get_FunctionType(*proc_fn)->m_is_restriction,
                    "asr.verify.trait_requirement.procedure_is_restriction",
                    "A normalized trait requirement must be a restriction procedure");
                auto same = [&](ASR::expr_t *required, ASR::expr_t *actual) {
                    ASR::ttype_t *a = ASRUtils::expr_type(required);
                    ASR::ttype_t *b = ASRUtils::expr_type(actual);
                    if (ASRUtils::trait_associated_type(required)) {
                        // The constraint checks the exact mapping below.
                        return ASRUtils::extract_n_dims_from_ttype(a) ==
                                ASRUtils::extract_n_dims_from_ttype(b) &&
                            ASRUtils::is_pointer(a) == ASRUtils::is_pointer(b) &&
                            ASRUtils::is_allocatable(a) == ASRUtils::is_allocatable(b);
                    }
                    if (!ASRUtils::contains_trait_itself(a)) {
                        return ASRUtils::trait_types_equal(required, actual);
                    }
                    return ASRUtils::extract_n_dims_from_ttype(a) ==
                            ASRUtils::extract_n_dims_from_ttype(b) &&
                        ASR::is_a<ASR::TypeParameter_t>(*ASRUtils::extract_type(b));
                };
                for (size_t i = 0; i < proc_fn->n_args && i < member_fn->n_args; i++) {
                    check(same(member_fn->m_args[i], proc_fn->m_args[i]),
                        "asr.verify.trait_requirement.operation_signature",
                        "An initializer or operator requirement has its member's argument types");
                }
                check(!member_fn->m_return_var || !proc_fn->m_return_var ||
                        same(member_fn->m_return_var, proc_fn->m_return_var),
                    "asr.verify.trait_requirement.operation_signature",
                    "An initializer or operator requirement has its member's result type");
            } else if (member) {
                ASR::Function_t *member_fn = ASR::down_cast<ASR::Function_t>(member);
                check(proc_fn->n_args ==
                        ASRUtils::trait_compared_arguments(*member_fn).size() + 1,
                    "asr.verify.trait_requirement.normalized_arg_count",
                    "A trait requirement procedure must take its trait member's receiver, "
                    "or a dispatch argument, first and then the member's other arguments");
                check(ASRUtils::get_FunctionType(*proc_fn)->m_is_restriction,
                    "asr.verify.trait_requirement.procedure_is_restriction",
                    "A normalized trait requirement must be a restriction procedure");
                auto associated = ASRUtils::trait_associated_parameters(
                    proc_fn->m_symtab->parent,
                    ASRUtils::trait_type_parameter(proc_fn->m_args[0]));
                auto mismatch = ASRUtils::trait_method_mismatch(*member_fn, *proc_fn,
                    0, 1, false, associated, ASRUtils::trait_effective_associated_types(
                        proc_fn->m_symtab->parent,
                        ASRUtils::trait_type_parameter(proc_fn->m_args[0])));
                check(mismatch.difference == ASRUtils::TraitMethodDifference::None,
                    "asr.verify.trait_requirement.signature_matches",
                    "A normalized trait requirement must preserve its member's signature: "
                        + mismatch.message);
            }
        }
    }

    void visit_trait_binding(const trait_binding_t &x) {
        auto check = [&](bool condition, const std::string &code,
                const std::string &message) {
            ASRUtils::require_impl(condition, code, message, x.loc, diagnostics);
        };
        check(x.m_member && x.m_procedure,
            "asr.verify.trait_binding.symbols_required",
            "trait binding member and procedure must be present");
        if (x.m_is_nopass) {
            check(x.m_self_argument == nullptr,
                "asr.verify.trait_binding.nopass_has_no_receiver",
                "nopass trait bindings must not name a self argument");
        } else {
            check(x.m_self_argument != nullptr,
                "asr.verify.trait_binding.receiver_required",
                "trait bindings with pass receivers must name a self argument");
        }
        if (!check_external) return;
        ASR::symbol_t *member = check_external
            ? ASRUtils::symbol_get_past_external(x.m_member) : x.m_member;
        ASR::symbol_t *procedure = check_external
            ? ASRUtils::symbol_get_past_external(x.m_procedure) : x.m_procedure;
        check(ASRUtils::trait_method_function(member) != nullptr,
            "asr.verify.trait_binding.member_is_function",
            "A trait binding member must be an ordinary or generic procedure, not " +
                std::string(x.m_member ? ASRUtils::symbol_type_name(*x.m_member) : "<null>"));
        check(ASRUtils::trait_method_function(procedure) != nullptr,
            "asr.verify.trait_binding.procedure_is_function",
            "A trait binding procedure must be an ordinary or generic procedure, not " +
                std::string(x.m_procedure ? ASRUtils::symbol_type_name(*x.m_procedure) : "<null>"));
        if (procedure) {
            ASR::Function_t *proc = ASRUtils::trait_method_function(procedure);
            check(proc->m_function_signature != nullptr &&
                    ASR::is_a<ASR::FunctionType_t>(*proc->m_function_signature),
                "asr.verify.trait_binding.procedure_signature_required",
                "A trait binding procedure must have a function signature");
            // A separate module procedure's interface is bound like an
            // ordinary type-bound procedure: its body is in a submodule,
            // which may be compiled separately.
            ASR::FunctionType_t *proc_type = ASRUtils::get_FunctionType(*proc);
            check(proc_type->m_deftype != ASR::deftypeType::Interface ||
                    proc_type->m_module,
                "asr.verify.trait_binding.procedure_is_implementation",
                "A trait binding procedure must be a concrete implementation");
        }
        std::map<ASR::symbol_t*, ASR::symbol_t*> parameters;
        auto mismatch = ASRUtils::trait_generic_correspondence(
            *ASRUtils::trait_method_function(member),
            *ASRUtils::trait_method_function(procedure), parameters);
        check(mismatch.empty(), "asr.verify.trait_binding.generic_contract",
            "A generic binding must preserve its universally quantified contract: " + mismatch);
        if (x.m_self_argument) {
            ASR::Function_t *proc = ASRUtils::trait_method_function(procedure);
            bool found = false;
            for (size_t i = 0; i < proc->n_args; i++) {
                if (!ASR::is_a<ASR::Var_t>(*proc->m_args[i])) continue;
                ASR::symbol_t *arg = ASRUtils::symbol_get_past_external(
                    ASR::down_cast<ASR::Var_t>(proc->m_args[i])->m_v);
                if (arg && ASR::is_a<ASR::Variable_t>(*arg) &&
                        std::string(ASRUtils::symbol_name(arg)) == x.m_self_argument) {
                    found = true;
                    break;
                }
            }
            check(found, "asr.verify.trait_binding.receiver_is_argument",
                "Trait binding self argument '" +
                std::string(x.m_self_argument) + "' is not present in procedure '" +
                std::string(x.m_procedure ? ASRUtils::symbol_name(x.m_procedure) : "<null>") + "'");
        }
    }

    ASRUtils::TraitHierarchy verify_trait_hierarchy(const ASR::Trait_t &trait,
            const Location &loc) {
        auto hierarchy = ASRUtils::trait_hierarchy(trait, check_external);
        ASRUtils::require_impl(hierarchy.error != ASRUtils::TraitHierarchyError::Cycle,
            "asr.verify.trait.inheritance_cycle",
            "Trait inheritance must not contain a cycle", loc, diagnostics);
        ASRUtils::require_impl(hierarchy.error != ASRUtils::TraitHierarchyError::Parent,
            "asr.verify.trait.parent_is_trait",
            "Trait parents must be resolved Trait symbols", loc, diagnostics);
        ASRUtils::require_impl(hierarchy.error != ASRUtils::TraitHierarchyError::Member,
            "asr.verify.trait.member_provenance",
            "Trait members must be Functions owned by their defining trait", loc, diagnostics);
        return hierarchy;
    }

    static bool constant_length_character(ASR::ttype_t *type) {
        int64_t length;
        return ASR::is_a<ASR::String_t>(*type) &&
            ASRUtils::constant_string_length(type, length) && length >= 0;
    }

    static bool type_set_concrete_kind(ASR::ttype_t *type) {
        if (!type || !(ASR::is_a<ASR::Integer_t>(*type) ||
                ASR::is_a<ASR::Real_t>(*type) ||
                ASR::is_a<ASR::Complex_t>(*type) ||
                ASR::is_a<ASR::Logical_t>(*type))) return false;
        int64_t kind = ASRUtils::extract_kind_from_ttype_t(type);
        // The ordinary type verifier also admits unresolved PDT kinds >= 1000.
        return kind > 0 && kind < 1000;
    }

    // An intrinsic scalar type of a concrete kind and, for character, a
    // constant length: a possible type-set member or operand.
    static bool type_set_intrinsic_type(ASR::ttype_t *type) {
        return type_set_concrete_kind(type) || (type && constant_length_character(type) &&
            ASRUtils::is_supported_character_kind(ASRUtils::extract_kind_from_ttype_t(type)));
    }

    // A type-set member: a concrete scalar intrinsic type, or the character
    // length wildcard of a kind.
    static bool type_set_member_type(ASR::ttype_t *type) {
        return type_set_intrinsic_type(type) || (ASRUtils::is_type_set_length_wildcard(type) &&
            !ASR::down_cast<ASR::String_t>(type)->m_len &&
            ASRUtils::is_supported_character_kind(ASRUtils::extract_kind_from_ttype_t(type)));
    }

    // Whether `type`, of a dummy of `witness`, is that of a length wildcard
    // `member`: its kind and an assumed length, which the
    // string_length_arguments pass makes the dummy's hidden length.
    bool length_wildcard_dummy_type(const Function_t &witness, ASR::ttype_t *type,
            ASR::ttype_t *member) const {
        if (!ASRUtils::is_type_set_length_wildcard(member) || !type ||
                !ASR::is_a<ASR::String_t>(*type) ||
                !ASRUtils::types_equal(type, member, nullptr, nullptr)) return false;
        auto *string = ASR::down_cast<ASR::String_t>(type);
        if (string->m_len_kind == ASR::string_length_kindType::AssumedLength) {
            return !string->m_len;
        }
        if (!check_string_length_arguments ||
                string->m_len_kind != ASR::string_length_kindType::ExpressionLength ||
                !string->m_len || !ASR::is_a<Var_t>(*string->m_len)) return false;
        auto *length = ASRUtils::symbol_get_past_external(
            ASR::down_cast<Var_t>(string->m_len)->m_v);
        for (const auto &hidden : hidden_string_lengths(witness)) {
            if (hidden.second == length) return true;
        }
        return false;
    }

    void visit_Trait(const Trait_t &x) {
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_name != nullptr,
            "The Trait::m_name cannot be nullptr");
        require(x.m_symtab != nullptr,
            "The Trait::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The Trait::m_symtab->parent is not the right parent");
        ASR::symbol_t *trait_scope_owner = nullptr;
        if (x.m_symtab->parent != nullptr &&
                x.m_symtab->parent->asr_owner != nullptr &&
                ASR::is_a<ASR::symbol_t>(*x.m_symtab->parent->asr_owner)) {
            trait_scope_owner = ASR::down_cast<ASR::symbol_t>(x.m_symtab->parent->asr_owner);
        }
        require_id(trait_scope_owner != nullptr &&
                (ASR::is_a<ASR::Module_t>(*trait_scope_owner) ||
                 ASR::is_a<ASR::Program_t>(*trait_scope_owner) ||
                 ASR::is_a<ASR::Template_t>(*trait_scope_owner) ||
                 (ASR::is_a<ASR::Function_t>(*trait_scope_owner) &&
                  ASRUtils::trait_runtime_contract(const_cast<symbol_t*>(&x.base)) &&
                  ASRUtils::trait_runtime_contract(const_cast<symbol_t*>(&x.base))->m_anonymous)),
            "asr.verify.trait.scope_is_module",
            "Traits must be declared in a module, program or defining template scope");
        if (ASR::is_a<ASR::Template_t>(*trait_scope_owner)) {
            require_id(x.m_kind == ASR::trait_kindType::IntrinsicTypeSet &&
                    x.m_access == ASR::accessType::Private,
                "asr.verify.trait.inline_is_private_type_set",
                "A template-owned trait must be a private intrinsic type set");
            size_t bindings = 0;
            for (const auto &entry : parent_symtab->get_scope()) {
                if (!ASR::is_a<ASR::TraitConstraint_t>(*entry.second)) continue;
                auto *constraint = ASR::down_cast<ASR::TraitConstraint_t>(entry.second);
                if (constraint->m_trait == &x.base) bindings++;
            }
            require_id(bindings == 1,
                "asr.verify.trait.inline_has_one_binder",
                "An inline type set must belong to exactly one defining generic binder");
        }
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "Trait::m_symtab->counter must be unique");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The Trait::m_symtab::asr_owner must point to Trait");
        require(ASRUtils::symbol_symtab(down_cast<symbol_t>(current_symtab->asr_owner)) == current_symtab,
            "The asr_owner invariant failed");
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        require_id(x.m_kind == ASR::trait_kindType::UniversalTrait ||
                x.m_kind == ASR::trait_kindType::IntrinsicTypeSet,
            "asr.verify.trait.category", "Trait category must be valid");
        require_id(x.m_kind != ASR::trait_kindType::UniversalTrait ||
                x.n_member_types == 0,
            "asr.verify.trait.universal_has_no_members",
            "A universal trait must not have finite type members");
        if (x.m_kind == ASR::trait_kindType::IntrinsicTypeSet) {
            require_id(x.n_member_types > 0 && x.m_member_types &&
                    x.n_parents == 0 && x.m_symtab->get_scope().empty(),
                "asr.verify.trait.finite_category",
                "An intrinsic type set must be nonempty and have no nominal methods or parents");
            for (size_t i = 0; i < x.n_member_types; i++) {
                auto *type = x.m_member_types[i];
                require_id(type_set_member_type(type),
                    "asr.verify.trait.intrinsic_member",
                    "An intrinsic type-set member must be a concrete scalar intrinsic type "
                    "or a character length wildcard");
                visit_ttype(*type);
                for (size_t j = 0; j < i; j++) {
                    require_id(!ASRUtils::type_set_members_equal(type, x.m_member_types[j]) &&
                            !ASRUtils::type_set_member_admits(type, x.m_member_types[j]) &&
                            !ASRUtils::type_set_member_admits(x.m_member_types[j], type),
                        "asr.verify.trait.unique_member",
                        "Type-set members must be unique, and a length wildcard is the only "
                        "member of its kind");
                }
            }
        }
        for (auto &a : x.m_symtab->get_scope()) {
            if (ASRUtils::is_trait_type_declaration(*a.second)) {
                // `itself` or an associated type, `type :: Element`.
                auto *declaration = ASR::down_cast<ASR::Variable_t>(a.second);
                require_id(x.m_kind == ASR::trait_kindType::UniversalTrait &&
                        !declaration->m_type_declaration && !declaration->m_symbolic_value &&
                        !declaration->m_value,
                    "asr.verify.trait.type_declaration",
                    "Only a universal trait declares types, as bare type parameters");
                this->visit_symbol(*a.second);
                continue;
            }
            require_id(ASRUtils::trait_method_function(a.second) != nullptr,
                "asr.verify.trait.member_is_function",
                "Trait '" + std::string(x.m_name) + "' members must be abstract procedures");
            ASR::Function_t *fn = ASRUtils::trait_method_function(a.second);
            require_id(fn->m_function_signature != nullptr,
                "asr.verify.trait.member_signature_required",
                "Trait '" + std::string(x.m_name) +
                "' members must have a signature");
            ASR::FunctionType_t *ftype = ASRUtils::get_FunctionType(*fn);
            require_id(ftype->m_deftype == ASR::deftypeType::Interface,
                "asr.verify.trait.member_is_interface",
                "Trait '" + std::string(x.m_name) +
                "' members must be abstract interface procedures");
            require_id(fn->n_body == 0,
                "asr.verify.trait.member_has_no_body",
                "Trait '" + std::string(x.m_name) +
                "' members must not have a body");
            // The explicit receiver of a message: at most one dummy with
            // pass_attr Pass, a scalar `type(itself)` without the pointer,
            // allocatable or value attribute (F2018 C760). Initializer and
            // operator requirements have none.
            size_t receivers = 0;
            for (size_t i = 0; i < fn->n_args; i++) {
                auto *dummy = ASRUtils::expr_to_variable_or_null(fn->m_args[i]);
                if (!dummy || !ASRUtils::is_trait_receiver_dummy(*dummy)) continue;
                receivers++;
                require_id(ASRUtils::contains_trait_itself(dummy->m_type) &&
                        !ASRUtils::is_array(dummy->m_type) &&
                        !ASRUtils::is_pointer(dummy->m_type) &&
                        !ASRUtils::is_allocatable(dummy->m_type) && !dummy->m_value_attr &&
                        dummy->m_presence == ASR::presenceType::Required &&
                        ASRUtils::is_arg_dummy(dummy->m_intent) && !dummy->m_self_argument,
                    "asr.verify.trait.receiver",
                    "The receiver of a trait message must be a required scalar type(itself) "
                    "dummy without the pointer, allocatable or value attribute");
            }
            require_id(receivers <= 1,
                "asr.verify.trait.receiver_unique",
                "A trait message has at most one receiver");
            require_id(receivers == 0 || !ASRUtils::trait_member_operation(a.second),
                "asr.verify.trait.operation_receiver",
                "Initializer and operator requirements have no receiver");
            this->visit_symbol(*a.second);
        }
        require_id(x.n_operations == 0 || (x.m_operations &&
                x.m_kind == ASR::trait_kindType::UniversalTrait),
            "asr.verify.trait.operations_universal",
            "Only a universal trait has initializer and operator requirements");
        for (size_t i = 0; i < x.n_operations; i++) {
            const auto &operation = x.m_operations[i];
            ASR::Function_t *member = operation.m_member &&
                ASR::is_a<ASR::Function_t>(*operation.m_member)
                ? ASR::down_cast<ASR::Function_t>(operation.m_member) : nullptr;
            require_id(member && operation.m_operation &&
                    x.m_symtab->get_symbol(member->m_name) == operation.m_member,
                "asr.verify.trait.operation_member",
                "A trait operation must be a nongeneric member function of that trait");
            for (size_t j = 0; j < i; j++) {
                require_id(x.m_operations[j].m_member != operation.m_member,
                    "asr.verify.trait.operation_unique",
                    "A trait member has at most one operation");
            }
            bool conversion = ASR::is_a<ASR::TypeSetConversion_t>(*operation.m_operation);
            require_id(member->m_return_var && (!conversion || (
                    ASRUtils::contains_trait_itself(ASRUtils::expr_type(member->m_return_var)) &&
                    !ASRUtils::is_array(ASRUtils::expr_type(member->m_return_var)))),
                "asr.verify.trait.operation_result",
                "An initializer requirement returns the implementing type and an operator "
                "requirement is a function");
            if (!ASR::is_a<ASR::TypeSetConversion_t>(*operation.m_operation)) {
                bool itself = false;
                for (size_t j = 0; j < member->n_args; j++) {
                    itself |= ASRUtils::contains_trait_itself(
                        ASRUtils::expr_type(member->m_args[j]));
                }
                require_id(member->n_args == 2 && itself,
                    "asr.verify.trait.operator_operands",
                    "A binary operator requirement has two operands, one of them itself");
            }
        }
        require(x.n_parents == 0 || x.m_parents != nullptr,
            "Trait parent references must be present");
        for (size_t i = 0; i < x.n_parents; i++) {
            require(x.m_parents[i] != nullptr,
                "Trait parent cannot be nullptr");
            require_id(symtab_in_scope(x.m_symtab->parent, x.m_parents[i]),
                "asr.verify.trait.parent_in_scope",
                "Trait parents must be referenced through visible symbols");
        }
        auto hierarchy = verify_trait_hierarchy(x, x.base.base.loc);
        if (check_external) {
            for (auto *trait : hierarchy.traits) {
                require_id(trait == &x ||
                        trait->m_kind == ASR::trait_kindType::UniversalTrait,
                    "asr.verify.trait.universal_parent",
                    "Inheritance from a type-set trait is not supported");
            }
            std::map<std::string, std::vector<ASR::Function_t*>> methods;
            for (ASR::symbol_t *member : hierarchy.members) {
                if (ASRUtils::trait_member_operation(member)) continue;
                auto *method = ASRUtils::trait_method_function(member);
                auto &known = methods[ASRUtils::trait_message_name(member)];
                for (auto *previous : known) {
                    auto mismatch = ASRUtils::trait_method_mismatch(*previous, *method);
                    if (mismatch.difference == ASRUtils::TraitMethodDifference::None) {
                        mismatch = ASRUtils::trait_receiver_mismatch(*previous, *method);
                    }
                    require_id(ASRUtils::trait_messages_combine(*previous, *method),
                        "asr.verify.trait.inherited_signature_matches",
                        "Same-name trait requirements must have equivalent signatures, "
                        "unless they are overloaded generic messages: " + mismatch.message);
                }
                known.push_back(method);
            }
        }
        // Overloaded generic messages (E6): each set names at least two
        // generic messages of this trait, each in one set, and no other
        // member of the trait declares the set's name.
        std::set<ASR::symbol_t*> overloaded;
        std::set<std::string> overload_names;
        for (size_t i = 0; i < x.n_overloads; i++) {
            const auto &set = x.m_overloads[i];
            bool valid = set.m_name && set.n_members >= 2 &&
                overload_names.insert(set.m_name).second;
            for (size_t j = 0; valid && j < set.n_members; j++) {
                ASR::symbol_t *member = set.m_members[j];
                valid = member && ASR::is_a<ASR::Template_t>(*member) &&
                    ASRUtils::symbol_parent_symtab(member) == x.m_symtab &&
                    x.m_symtab->get_symbol(ASRUtils::symbol_name(member)) == member &&
                    ASRUtils::trait_method_function(member) &&
                    !ASRUtils::trait_member_operation(member) &&
                    bool(ASRUtils::trait_method_function(member)->m_return_var) ==
                        bool(ASRUtils::trait_method_function(set.m_members[0])->m_return_var) &&
                    overloaded.insert(member).second;
                // The members are pairwise different requirements.
                for (size_t k = 0; valid && k < j; k++) {
                    valid = !ASRUtils::trait_messages_correspond(
                        *ASRUtils::trait_method_function(set.m_members[k]),
                        *ASRUtils::trait_method_function(member));
                }
            }
            require_id(valid, "asr.verify.trait.overloads",
                "An overload set names two or more distinct generic messages of its trait "
                "that do not correspond");
        }
        for (const auto &entry : x.m_symtab->get_scope()) {
            require_id(!overload_names.count(entry.first) || overloaded.count(entry.second),
                "asr.verify.trait.overloads",
                "No member other than its overloads is named by an overload set");
        }
        current_symtab = parent_symtab;
    }

    static bool same_variable(ASR::expr_t *left, ASR::expr_t *right) {
        return left && right && ASR::is_a<ASR::Var_t>(*left) &&
            ASR::is_a<ASR::Var_t>(*right) &&
            ASR::down_cast<ASR::Var_t>(left)->m_v ==
                ASR::down_cast<ASR::Var_t>(right)->m_v;
    }

    bool type_set_witness_expression(const ASR::type_set_requirement_t &requirement,
            ASR::Function_t *witness, ASR::ttype_t *member, ASR::expr_t *value) {
        auto *operation = requirement.m_operation;
        if (ASR::is_a<ASR::TypeSetBinary_t>(*operation)) {
            ASR::expr_t *left = nullptr, *right = nullptr, *constant = nullptr;
            ASR::binopType op = ASR::binopType::Pow;
            if (ASR::is_a<ASR::IntegerBinOp_t>(*value) && ASR::is_a<ASR::Integer_t>(*member)) {
                auto *expr = ASR::down_cast<ASR::IntegerBinOp_t>(value);
                left = expr->m_left; right = expr->m_right; op = expr->m_op; constant = expr->m_value;
            } else if (ASR::is_a<ASR::RealBinOp_t>(*value) && ASR::is_a<ASR::Real_t>(*member)) {
                auto *expr = ASR::down_cast<ASR::RealBinOp_t>(value);
                left = expr->m_left; right = expr->m_right; op = expr->m_op; constant = expr->m_value;
            } else if (ASR::is_a<ASR::ComplexBinOp_t>(*value) && ASR::is_a<ASR::Complex_t>(*member)) {
                auto *expr = ASR::down_cast<ASR::ComplexBinOp_t>(value);
                left = expr->m_left; right = expr->m_right; op = expr->m_op; constant = expr->m_value;
            }
            return explicit_argument_count(*witness) == 2 && !constant &&
                op == ASR::down_cast<ASR::TypeSetBinary_t>(operation)->m_op &&
                (op == ASR::Add || op == ASR::Sub || op == ASR::Mul ||
                    op == ASR::Div || op == ASR::Pow) &&
                same_variable(left, witness->m_args[0]) &&
                same_variable(right, witness->m_args[1]);
        }
        if (ASR::is_a<ASR::TypeSetComparison_t>(*operation)) {
            ASR::expr_t *left = nullptr, *right = nullptr, *constant = nullptr;
            auto op = ASR::down_cast<ASR::TypeSetComparison_t>(operation)->m_op;
            if (ASR::is_a<ASR::IntegerCompare_t>(*value) && ASR::is_a<ASR::Integer_t>(*member)) {
                auto *expr = ASR::down_cast<ASR::IntegerCompare_t>(value);
                if (expr->m_op != op) return false;
                left = expr->m_left; right = expr->m_right; constant = expr->m_value;
            } else if (ASR::is_a<ASR::RealCompare_t>(*value) && ASR::is_a<ASR::Real_t>(*member)) {
                auto *expr = ASR::down_cast<ASR::RealCompare_t>(value);
                if (expr->m_op != op) return false;
                left = expr->m_left; right = expr->m_right; constant = expr->m_value;
            } else if (ASR::is_a<ASR::ComplexCompare_t>(*value) && ASR::is_a<ASR::Complex_t>(*member)) {
                auto *expr = ASR::down_cast<ASR::ComplexCompare_t>(value);
                if (expr->m_op != op || (op != ASR::Eq && op != ASR::NotEq)) return false;
                left = expr->m_left; right = expr->m_right; constant = expr->m_value;
            } else if (ASR::is_a<ASR::StringCompare_t>(*value) && ASR::is_a<ASR::String_t>(*member)) {
                auto *expr = ASR::down_cast<ASR::StringCompare_t>(value);
                if (expr->m_op != op) return false;
                left = expr->m_left; right = expr->m_right; constant = expr->m_value;
            }
            return explicit_argument_count(*witness) == 2 && !constant &&
                same_variable(left, witness->m_args[0]) &&
                same_variable(right, witness->m_args[1]);
        }
        if (ASR::is_a<ASR::TypeSetLogical_t>(*operation)) {
            if (!ASR::is_a<ASR::LogicalBinOp_t>(*value) || !ASR::is_a<ASR::Logical_t>(*member)) {
                return false;
            }
            auto *expr = ASR::down_cast<ASR::LogicalBinOp_t>(value);
            auto op = ASR::down_cast<ASR::TypeSetLogical_t>(operation)->m_op;
            return explicit_argument_count(*witness) == 2 && !expr->m_value &&
                expr->m_op == op &&
                op != ASR::logicalbinopType::Xor &&
                same_variable(expr->m_left, witness->m_args[0]) &&
                same_variable(expr->m_right, witness->m_args[1]);
        }
        if (ASR::is_a<ASR::TypeSetConcat_t>(*operation)) {
            if (!ASR::is_a<ASR::IntrinsicElementalFunction_t>(*value) ||
                    !ASR::is_a<ASR::String_t>(*member)) return false;
            auto *call = ASR::down_cast<ASR::IntrinsicElementalFunction_t>(value);
            return explicit_argument_count(*witness) == 2 && !call->m_value &&
                call->m_overload_id == 0 &&
                call->m_intrinsic_id == static_cast<int64_t>(
                    ASRUtils::IntrinsicElementalFunctions::StringConcat) &&
                call->n_args == 2 && same_variable(call->m_args[0], witness->m_args[0]) &&
                same_variable(call->m_args[1], witness->m_args[1]);
        }
        if (explicit_argument_count(*witness) != 1) return false;
        auto *arg = witness->m_args[0];
        auto *source = ASRUtils::expr_type(arg);
        if (ASR::is_a<ASR::Logical_t>(*member)) {
            // The intrinsic LOGICAL converts only between logical kinds.
            if (!ASR::is_a<ASR::Logical_t>(*source)) return false;
            if (same_variable(value, arg)) {
                return ASRUtils::types_equal(source, member, nullptr, nullptr);
            }
            if (ASR::is_a<ASR::Cast_t>(*value)) {
                auto *cast = ASR::down_cast<ASR::Cast_t>(value);
                return same_variable(cast->m_arg, arg) && !cast->m_value && !cast->m_dest &&
                    cast->m_kind == ASR::cast_kindType::LogicalToLogical;
            }
            if (!ASR::is_a<ASR::IntrinsicElementalFunction_t>(*value)) return false;
            auto *call = ASR::down_cast<ASR::IntrinsicElementalFunction_t>(value);
            return call->m_intrinsic_id == static_cast<int64_t>(
                    ASRUtils::IntrinsicElementalFunctions::Logical) &&
                !call->m_value && call->m_overload_id == 0 && call->n_args == 1 &&
                same_variable(call->m_args[0], arg);
        }
        if (!ASR::is_a<ASR::Integer_t>(*member) && !ASR::is_a<ASR::Real_t>(*member) &&
                !ASR::is_a<ASR::Complex_t>(*member)) return false;
        if (!ASR::is_a<ASR::Integer_t>(*source) && !ASR::is_a<ASR::Real_t>(*source) &&
                !ASR::is_a<ASR::Complex_t>(*source)) return false;
        if (same_variable(value, arg)) {
            return ASRUtils::types_equal(source, member, nullptr, nullptr);
        }
        if (ASR::is_a<ASR::Cast_t>(*value)) {
            auto *cast = ASR::down_cast<ASR::Cast_t>(value);
            if (!same_variable(cast->m_arg, arg) || cast->m_value ||
                    cast->m_dest) return false;
            ASR::cast_kindType expected;
            if (ASR::is_a<ASR::Integer_t>(*member)) {
                expected = ASR::is_a<ASR::Integer_t>(*source) ? ASR::cast_kindType::IntegerToInteger :
                    ASR::is_a<ASR::Real_t>(*source) ? ASR::cast_kindType::RealToInteger :
                    ASR::cast_kindType::ComplexToInteger;
            } else if (ASR::is_a<ASR::Real_t>(*member)) {
                expected = ASR::is_a<ASR::Integer_t>(*source) ? ASR::cast_kindType::IntegerToReal :
                    ASR::is_a<ASR::Real_t>(*source) ? ASR::cast_kindType::RealToReal :
                    ASR::cast_kindType::ComplexToReal;
            } else {
                expected = ASR::is_a<ASR::Integer_t>(*source) ? ASR::cast_kindType::IntegerToComplex :
                    ASR::is_a<ASR::Real_t>(*source) ? ASR::cast_kindType::RealToComplex :
                    ASR::cast_kindType::ComplexToComplex;
            }
            return cast->m_kind == expected;
        }
        if (!ASR::is_a<ASR::IntrinsicElementalFunction_t>(*value)) return false;
        auto *call = ASR::down_cast<ASR::IntrinsicElementalFunction_t>(value);
        using Intrinsic = ASRUtils::IntrinsicElementalFunctions;
        auto expected = ASR::is_a<ASR::Integer_t>(*member) ? Intrinsic::Int :
            ASR::is_a<ASR::Real_t>(*member) ? Intrinsic::Real : Intrinsic::Cmplx;
        if (call->m_intrinsic_id != static_cast<int64_t>(expected) ||
                call->m_value || call->m_overload_id != 0 || !call->n_args ||
                !same_variable(call->m_args[0], arg)) return false;
        if (expected != Intrinsic::Cmplx) return call->n_args == 1;
        if (call->n_args != 3 || !call->m_args[1] || !call->m_args[2] ||
                !ASR::is_a<ASR::IntegerConstant_t>(*call->m_args[2]) ||
                ASR::down_cast<ASR::IntegerConstant_t>(call->m_args[2])->m_n !=
                    ASRUtils::extract_kind_from_ttype_t(member)) return false;
        return ASR::is_a<ASR::RealConstant_t>(*call->m_args[1]) &&
            ASR::down_cast<ASR::RealConstant_t>(call->m_args[1])->m_r == 0.0;
    }

    void verify_type_set_requirements(const TraitConstraint_t &constraint,
            const Trait_t &trait) {
        const auto &x = constraint;
        require_id(ASR::is_a<ASR::Template_t>(
                *ASRUtils::get_asr_owner(&constraint.base)),
            "asr.verify.type_set.template_scope",
            "An intrinsic type-set constraint must belong to a template");
        auto local_variable = [](ASR::expr_t *expr, ASR::Function_t *function,
                ASR::intentType intent) {
            if (!expr || !ASR::is_a<ASR::Var_t>(*expr)) return false;
            auto *symbol = ASR::down_cast<ASR::Var_t>(expr)->m_v;
            if (!symbol || !ASR::is_a<ASR::Variable_t>(*symbol)) return false;
            auto *variable = ASR::down_cast<ASR::Variable_t>(symbol);
            return variable->m_name && variable->m_type &&
                variable->m_parent_symtab == function->m_symtab &&
                function->m_symtab->get_symbol(variable->m_name) == symbol &&
                variable->m_intent == intent &&
                variable->m_presence == ASR::presenceType::Required;
        };
        require_id(constraint.n_requirements == 0,
            "asr.verify.type_set.no_nominal_requirements",
            "An intrinsic type set has no nominal receiver requirements");
        require_id(constraint.n_intrinsic_requirements == 0 ||
                constraint.m_intrinsic_requirements,
            "asr.verify.type_set.requirements_present",
            "Intrinsic requirements must be present");
        std::set<ASR::symbol_t*> procedures;
        const std::string parameter = ASR::down_cast<ASR::TypeParameter_t>(
            ASRUtils::symbol_type(constraint.m_parameter))->m_param;
        for (size_t i = 0; i < constraint.n_intrinsic_requirements; i++) {
            const auto &requirement = constraint.m_intrinsic_requirements[i];
            require_id(requirement.m_procedure &&
                    ASR::is_a<ASR::Function_t>(*requirement.m_procedure) &&
                    ASR::down_cast<ASR::Function_t>(requirement.m_procedure)->m_symtab &&
                    ASRUtils::symbol_parent_symtab(requirement.m_procedure) ==
                        constraint.m_parent_symtab &&
                    procedures.insert(requirement.m_procedure).second &&
                    requirement.m_operation,
                "asr.verify.type_set.requirement_scope",
                "Each intrinsic restriction must be a unique function owned by its constraint scope");
            auto *procedure = ASR::down_cast<ASR::Function_t>(requirement.m_procedure);
            require_id(procedure->m_function_signature &&
                    ASR::is_a<ASR::FunctionType_t>(*procedure->m_function_signature) &&
                    ASRUtils::get_FunctionType(procedure)->m_is_restriction &&
                    ASRUtils::get_FunctionType(procedure)->m_deftype == ASR::deftypeType::Interface &&
                    procedure->n_body == 0 &&
                    local_variable(procedure->m_return_var, procedure, ASR::intentType::ReturnVar),
                "asr.verify.type_set.restriction",
                "An intrinsic requirement must be a bodyless function restriction");
            const bool conversion = ASR::is_a<ASR::TypeSetConversion_t>(*requirement.m_operation);
            // Character dummies of witnesses gain hidden lengths after the
            // string_length_arguments pass; the operands precede them.
            const size_t n_operands = explicit_argument_count(*procedure);
            require_id(n_operands == (conversion ? 1u : 2u) && procedure->m_args,
                "asr.verify.type_set.arity",
                "An intrinsic restriction must have the operation's arity");
            for (size_t j = 0; j < procedure->n_args; j++) {
                require_id(local_variable(procedure->m_args[j], procedure, ASR::intentType::In),
                    "asr.verify.type_set.restriction_arguments",
                    "An intrinsic restriction has required read-only arguments");
            }
            const bool mixed = requirement.n_witnesses == 0;
            bool has_template_binder = false;
            for (size_t j = 0; j <= procedure->n_args; j++) {
                auto *type = ASRUtils::expr_type(j == procedure->n_args ?
                    procedure->m_return_var : procedure->m_args[j]);
                bool deferred = ASR::is_a<ASR::TypeParameter_t>(*type);
                if (mixed) {
                    bool template_param = false;
                    if (deferred) {
                        const char *pname = ASR::down_cast<ASR::TypeParameter_t>(type)->m_param;
                        ASR::symbol_t *psym = pname ? constraint.m_parent_symtab->get_symbol(pname) : nullptr;
                        template_param = psym && ASR::is_a<ASR::Variable_t>(*psym) &&
                            ASR::is_a<ASR::TypeParameter_t>(*ASRUtils::symbol_type(psym));
                        has_template_binder |= template_param;
                    }
                    require_id(template_param || (!deferred && type_set_intrinsic_type(type)),
                        "asr.verify.type_set.signature",
                        "A mixed intrinsic restriction must use template type parameters or concrete scalar types");
                } else {
                    require_id((deferred && parameter ==
                                ASR::down_cast<ASR::TypeParameter_t>(type)->m_param) ||
                            (!deferred && type_set_intrinsic_type(type)),
                        "asr.verify.type_set.signature",
                        "An intrinsic restriction must use its own scalar binder or a concrete scalar type");
                    require_id(conversion || j == procedure->n_args || deferred,
                        "asr.verify.type_set.same_binder",
                        "Binary intrinsic requirements must have two operands of their binder type");
                }
            }
            if (mixed) {
                require_id(has_template_binder,
                    "asr.verify.type_set.signature",
                    "A mixed intrinsic restriction must involve at least one template type parameter");
                continue;
            }
            require_id(requirement.n_witnesses == trait.n_member_types &&
                    requirement.m_witnesses,
                "asr.verify.type_set.total_proof",
                "An intrinsic requirement must prove every admitted member");
            std::set<size_t> members;
            for (size_t j = 0; j < requirement.n_witnesses; j++) {
                const auto &proof = requirement.m_witnesses[j];
                size_t index = trait.n_member_types;
                for (size_t k = 0; k < trait.n_member_types; k++) {
                    if (proof.m_member_type && ASRUtils::type_set_members_equal(
                            proof.m_member_type, trait.m_member_types[k])) index = k;
                }
                require_id(index != trait.n_member_types,
                    "asr.verify.type_set.member_in_set",
                    "A capability witness must belong to the declared type set");
                require_id(members.insert(index).second,
                    "asr.verify.type_set.unique_witness",
                    "A capability proof must not repeat a member");
                require_id(proof.m_procedure && ASR::is_a<ASR::Function_t>(*proof.m_procedure) &&
                        ASR::down_cast<ASR::Function_t>(proof.m_procedure)->m_symtab &&
                        ASRUtils::symbol_parent_symtab(proof.m_procedure) ==
                            constraint.m_parent_symtab,
                    "asr.verify.type_set.witness_scope",
                    "A capability witness must be a function owned by its template");
                auto *witness = ASR::down_cast<ASR::Function_t>(proof.m_procedure);
                require_id(witness->m_function_signature &&
                        ASR::is_a<ASR::FunctionType_t>(*witness->m_function_signature) &&
                        ASRUtils::get_FunctionType(witness)->m_deftype == ASR::deftypeType::Implementation &&
                        !ASRUtils::get_FunctionType(witness)->m_is_restriction &&
                        explicit_argument_count(*witness) == n_operands && witness->m_args &&
                        local_variable(witness->m_return_var, witness, ASR::intentType::ReturnVar),
                    "asr.verify.type_set.witness_signature",
                    "A capability witness must implement the restriction signature");
                require_id(witness->m_symtab->get_scope().size() == witness->n_args + 1,
                    "asr.verify.type_set.witness_locals",
                    "A one-operation witness has only its arguments and result");
                for (const auto &entry : witness->m_symtab->get_scope()) {
                    require_id(ASR::is_a<ASR::Variable_t>(*entry.second),
                        "asr.verify.type_set.witness_locals",
                        "Capability witness locals must be concrete variables");
                    auto *variable = ASR::down_cast<ASR::Variable_t>(entry.second);
                    require_id(variable->m_type &&
                            (type_set_intrinsic_type(variable->m_type) ||
                                length_wildcard_dummy_type(*witness, variable->m_type,
                                    proof.m_member_type)) &&
                            !variable->m_symbolic_value && !variable->m_value &&
                            variable->m_storage == ASR::storage_typeType::Default &&
                            variable->m_presence == ASR::presenceType::Required,
                        "asr.verify.type_set.witness_locals",
                        "Capability witness variables must be concrete and have no initializers");
                }
                std::set<ASR::symbol_t*> arguments;
                for (size_t k = 0; k < witness->n_args; k++) {
                    require_id(local_variable(witness->m_args[k], witness, ASR::intentType::In) &&
                            arguments.insert(ASR::down_cast<ASR::Var_t>(witness->m_args[k])->m_v).second &&
                            ASRUtils::EXPR2VAR(witness->m_args[k])->m_intent == ASR::intentType::In,
                        "asr.verify.type_set.witness_arguments",
                        "Capability witness arguments must be distinct read-only variables");
                }
                for (size_t k = 0; k <= n_operands; k++) {
                    auto *abstract = ASRUtils::expr_type(k == n_operands ?
                        procedure->m_return_var : procedure->m_args[k]);
                    auto *concrete = ASRUtils::expr_type(k == n_operands ?
                        witness->m_return_var : witness->m_args[k]);
                    auto *expected = ASR::is_a<ASR::TypeParameter_t>(*abstract) ?
                        proof.m_member_type : abstract;
                    require_id(ASRUtils::type_argument_types_equal(concrete, expected) ||
                            (k < n_operands &&
                                length_wildcard_dummy_type(*witness, concrete, expected)),
                        "asr.verify.type_set.witness_type",
                        "Witness arguments and result must have the substituted category and kind");
                }
                require_id(witness->n_body == 1 && witness->m_body &&
                        ASR::is_a<ASR::Assignment_t>(*witness->m_body[0]),
                    "asr.verify.type_set.witness_body",
                    "A capability witness must contain exactly one operation assignment");
                auto *assignment = ASR::down_cast<ASR::Assignment_t>(witness->m_body[0]);
                require_id(same_variable(assignment->m_target, witness->m_return_var) &&
                        assignment->m_value && !assignment->m_overloaded &&
                        ASRUtils::types_equal(ASRUtils::expr_type(assignment->m_value),
                            ASRUtils::expr_type(witness->m_return_var), nullptr, nullptr) &&
                        type_set_witness_expression(requirement, witness,
                            proof.m_member_type, assignment->m_value),
                    "asr.verify.type_set.witness_operation",
                    "The witness body must be precisely the recorded intrinsic operation");
                bool comparison = ASR::is_a<ASR::TypeSetComparison_t>(*requirement.m_operation);
                auto *result_type = ASRUtils::expr_type(witness->m_return_var);
                bool result = comparison ? ASR::is_a<ASR::Logical_t>(*result_type) :
                    ASRUtils::type_argument_types_equal(result_type, proof.m_member_type);
                int64_t length = 0, joined = 0;
                if (ASR::is_a<ASR::TypeSetConcat_t>(*requirement.m_operation)) {
                    // The concatenation of two members has twice their length.
                    result = ASR::is_a<ASR::String_t>(*result_type) &&
                        ASR::is_a<ASR::String_t>(*proof.m_member_type) &&
                        ASRUtils::extract_kind_from_ttype_t(result_type) ==
                            ASRUtils::extract_kind_from_ttype_t(proof.m_member_type) &&
                        ASRUtils::constant_string_length(proof.m_member_type, length) &&
                        ASRUtils::constant_string_length(result_type, joined) &&
                        joined == 2 * length;
                }
                require_id(result,
                    "asr.verify.type_set.operation_result",
                    "Comparison results must be logical, concatenations join their operands, "
                    "and other operations and conversions must preserve the member type");
            }
        }
    }

    void visit_TraitAssociatedType(const TraitAssociatedType_t &x) {
        require_id(x.m_parent_symtab &&
                x.m_parent_symtab->get_symbol(x.m_name) == &x.base,
            "asr.verify.trait_associated_type.scope",
            "An associated type mapping must belong to its generic scope");
        if (!check_external) return;
        auto *parameter = ASRUtils::symbol_get_past_external(x.m_parameter);
        auto *declaration = ASRUtils::symbol_get_past_external(x.m_associated_type);
        auto *placeholder = ASRUtils::symbol_get_past_external(x.m_type_parameter);
        auto *owner = ASRUtils::get_asr_owner(declaration);
        require_id(owner && ASR::is_a<Trait_t>(*owner) &&
                ASRUtils::is_trait_type_declaration(*declaration) &&
                std::string(ASRUtils::symbol_name(declaration)) !=
                    ASRUtils::trait_itself_name,
            "asr.verify.trait_associated_type.declaration",
            "An associated type mapping must name a declared associated type");
        require_id(parameter != placeholder &&
                ASRUtils::symbol_parent_symtab(parameter) == x.m_parent_symtab &&
                ASRUtils::symbol_parent_symtab(placeholder) == x.m_parent_symtab &&
                ASRUtils::is_trait_type_declaration(*parameter) &&
                ASRUtils::is_trait_type_declaration(*placeholder),
            "asr.verify.trait_associated_type.parameter",
            "The binder and its fresh associated parameter must be distinct type "
            "declarations in the generic scope");
        bool constrained = false;
        size_t mappings = 0, uses = 0;
        for (const auto &entry : x.m_parent_symtab->get_scope()) {
            if (ASR::is_a<TraitConstraint_t>(*entry.second)) {
                auto *constraint = ASR::down_cast<TraitConstraint_t>(entry.second);
                if (ASRUtils::symbol_get_past_external(constraint->m_parameter) !=
                        parameter) continue;
                auto hierarchy = ASRUtils::trait_hierarchy(*ASR::down_cast<Trait_t>(
                    ASRUtils::symbol_get_past_external(constraint->m_trait)));
                constrained |= std::find(hierarchy.traits.begin(), hierarchy.traits.end(),
                    ASR::down_cast<Trait_t>(owner)) != hierarchy.traits.end();
            } else if (ASR::is_a<TraitAssociatedType_t>(*entry.second)) {
                auto *mapping = ASR::down_cast<TraitAssociatedType_t>(entry.second);
                mappings += ASRUtils::symbol_get_past_external(mapping->m_parameter) ==
                        parameter &&
                    ASRUtils::symbol_get_past_external(mapping->m_associated_type) ==
                        declaration;
                uses += ASRUtils::symbol_get_past_external(mapping->m_type_parameter) ==
                    placeholder;
            }
        }
        require_id(constrained && mappings == 1 && uses == 1,
            "asr.verify.trait_associated_type.unique",
            "Each constrained binder must have its own unique associated type parameter");
    }

    void visit_TraitConstraint(const TraitConstraint_t &x) {
        require(x.m_name != nullptr,
            "The TraitConstraint::m_name cannot be nullptr");
        require(x.m_parent_symtab != nullptr,
            "TraitConstraint::m_parent_symtab cannot be nullptr");
        require(x.m_parent_symtab->get_symbol(std::string(x.m_name)) != nullptr,
            "TraitConstraint '" + std::string(x.m_name) +
            "' not found in parent_symtab symbol table");
        ASR::symbol_t *constraint_scope_owner = nullptr;
        if (x.m_parent_symtab->asr_owner != nullptr &&
                ASR::is_a<ASR::symbol_t>(*x.m_parent_symtab->asr_owner)) {
            constraint_scope_owner =
                ASR::down_cast<ASR::symbol_t>(x.m_parent_symtab->asr_owner);
        }
        require_id(constraint_scope_owner != nullptr &&
                (ASR::is_a<ASR::Function_t>(*constraint_scope_owner) ||
                 ASR::is_a<ASR::Template_t>(*constraint_scope_owner) ||
                 ASR::is_a<ASR::GenericTypeExtension_t>(*constraint_scope_owner)),
            "asr.verify.trait_constraint.scope_is_generic",
            "TraitConstraint must be declared in a generic function, template, or generic extension scope");
        symbol_t *symtab_sym = x.m_parent_symtab->get_symbol(std::string(x.m_name));
        const symbol_t *current_sym = &x.base;
        require(symtab_sym == current_sym,
            "TraitConstraint's parent symbol table does not point to it");
        require(id_symtab_map.find(x.m_parent_symtab->counter) != id_symtab_map.end(),
            "TraitConstraint::m_parent_symtab must be present in the ASR ("
                + std::string(x.m_name) + ")");
        if (!check_external) return;
        ASR::symbol_t *parameter = check_external
            ? ASRUtils::symbol_get_past_external(x.m_parameter) : x.m_parameter;
        ASR::symbol_t *trait = check_external
            ? ASRUtils::symbol_get_past_external(x.m_trait) : x.m_trait;
        require_id(parameter != nullptr && ASR::is_a<ASR::Variable_t>(*parameter),
            "asr.verify.trait_constraint.parameter_is_variable",
            "TraitConstraint parameter must be a Variable, not " +
                std::string(x.m_parameter ? ASRUtils::symbol_type_name(*x.m_parameter) : "<null>"));
        if (parameter) {
            ASR::Variable_t *param = ASR::down_cast<ASR::Variable_t>(parameter);
            require_id(ASRUtils::symbol_parent_symtab(parameter) == x.m_parent_symtab,
                "asr.verify.trait_constraint.parameter_scope",
                "TraitConstraint parameter must be declared in its parent symbol table");
            require_id(param->m_type != nullptr &&
                    ASR::is_a<ASR::TypeParameter_t>(*param->m_type),
                "asr.verify.trait_constraint.parameter_is_type_parameter",
                "TraitConstraint parameter must have a TypeParameter type");
        }
        if (trait && ASRUtils::trait_parameter_binder(trait)) {
            // A conformance constraint `P :: U` names an earlier trait
            // parameter of the same generic and has no operations.
            require_id(ASRUtils::symbol_parent_symtab(trait) == x.m_parent_symtab &&
                    trait != parameter && x.n_requirements == 0 &&
                    x.n_intrinsic_requirements == 0 && x.n_same_types == 0,
                "asr.verify.trait_constraint.conformance",
                "A conformance constraint names a trait parameter of its own generic "
                "and has no requirements");
            return;
        }
        require_id(trait != nullptr && ASR::is_a<ASR::Trait_t>(*trait),
            "asr.verify.trait_constraint.trait_is_trait",
            "TraitConstraint trait must be a Trait, not " +
                std::string(x.m_trait ? ASRUtils::symbol_type_name(*x.m_trait) : "<null>"));
        require_id(ASR::down_cast<ASR::Trait_t>(trait)->m_kind ==
                ASR::trait_kindType::IntrinsicTypeSet || x.n_intrinsic_requirements == 0,
            "asr.verify.trait_constraint.intrinsic_category",
            "Only a type-set constraint can have intrinsic requirements");
        auto associated = ASRUtils::trait_associated_parameters(x.m_parent_symtab, parameter);
        for (auto *declaration : ASRUtils::trait_declared_associated_types(
                *ASR::down_cast<Trait_t>(trait))) {
            require_id(associated.count(declaration),
                "asr.verify.trait_constraint.associated_types",
                "A constraint must map each declared associated type to a fresh parameter");
        }
        if (ASR::down_cast<ASR::Trait_t>(trait)->m_kind ==
                ASR::trait_kindType::IntrinsicTypeSet) {
            verify_type_set_requirements(x, *ASR::down_cast<ASR::Trait_t>(trait));
        }
        auto hierarchy = verify_trait_hierarchy(
            *ASR::down_cast<ASR::Trait_t>(trait), x.base.base.loc);
        auto effective = ASRUtils::trait_effective_associated_types(x.m_parent_symtab, parameter);
        std::set<ASR::symbol_t*> bounded;
        for (size_t i = 0; i < x.n_same_types; i++) {
            const auto &bound = x.m_same_types[i];
            auto *declaration = ASRUtils::symbol_get_past_external(bound.m_associated_type);
            require_id(associated.count(declaration) && bounded.insert(declaration).second,
                "asr.verify.trait_constraint.same_type_declaration",
                "An equality must name a unique associated declaration of its binder");
            auto *owner = ASRUtils::get_asr_owner(declaration);
            require_id(owner && ASR::is_a<Trait_t>(*owner) &&
                    std::find(hierarchy.traits.begin(), hierarchy.traits.end(),
                        ASR::down_cast<Trait_t>(owner)) != hierarchy.traits.end(),
                "asr.verify.trait_constraint.same_type_declaration",
                "An equality's associated declaration must belong to its trait hierarchy");
            auto *type = bound.m_type;
            auto *rhs = bound.m_type_declaration
                ? ASRUtils::symbol_get_past_external(bound.m_type_declaration) : nullptr;
            bool nominal = type && (ASR::is_a<StructType_t>(*type) ||
                ASR::is_a<TypeParameter_t>(*type));
            require_id(type && !ASRUtils::is_array(type) && !ASRUtils::is_pointer(type) &&
                    !ASRUtils::is_allocatable(type) && !ASRUtils::is_class_type(type) &&
                    (nominal ? rhs && symtab_in_scope(x.m_parent_symtab,
                        bound.m_type_declaration) &&
                        (ASR::is_a<StructType_t>(*type) ? ASR::is_a<Struct_t>(*rhs) &&
                            ASRUtils::types_equal(type,
                                ASR::down_cast<Struct_t>(rhs)->m_struct_signature,
                                nullptr, nullptr)
                            : ASRUtils::is_trait_type_declaration(*rhs) &&
                                ASRUtils::types_equal(type, ASRUtils::symbol_type(rhs),
                                    nullptr, nullptr))
                    : !rhs && (type_set_concrete_kind(type) || constant_length_character(type))),
                "asr.verify.trait_constraint.same_type_rhs",
                "An equality requires a scalar type with visible declaration metadata");
            require_id(effective.count(declaration) &&
                    ASRUtils::trait_type_argument_equal(effective.at(declaration),
                        {type, bound.m_type_declaration}),
                "asr.verify.trait_constraint.same_type_consistency",
                "Composed constraints must agree on each associated equality");
        }
        std::set<ASR::symbol_t*> trait_members(
            hierarchy.members.begin(), hierarchy.members.end());
        std::set<ASR::symbol_t*> required_members;
        for (size_t i = 0; i < x.n_requirements; i++) {
            visit_trait_requirement(x.m_requirements[i]);
            ASR::symbol_t *member = check_external
                ? ASRUtils::symbol_get_past_external(x.m_requirements[i].m_member)
                : x.m_requirements[i].m_member;
            // A generic message is the Template of its Function.
            ASR::Function_t *method = member ? ASRUtils::trait_method_function(member) : nullptr;
            ASR::Template_t *message = method ? ASRUtils::trait_method_template(*method) : nullptr;
            require_id(member != nullptr && (ASR::is_a<ASR::Function_t>(*member) ||
                    (message && member == &message->base)),
                "asr.verify.trait_constraint.member_is_function",
                "TraitConstraint requirement member must be a Function");
            require_id(trait_members.count(member) != 0,
                "asr.verify.trait_constraint.member_belongs_to_trait",
                "TraitConstraint requirement member must belong to the trait");
            ASR::symbol_t *procedure = ASRUtils::symbol_get_past_external(
                x.m_requirements[i].m_procedure);
            require_id(procedure && ASRUtils::symbol_parent_symtab(procedure) == x.m_parent_symtab,
                "asr.verify.trait_constraint.procedure_scope",
                "A normalized requirement must belong to its generic parameter's scope");
            bool specialization = message && ASR::is_a<ASR::Function_t>(*procedure);
            ASR::Function_t *function = nullptr;
            if (specialization) {
                // One tuple of type arguments used by the generic body.
                auto *generic = ASRUtils::trait_requirement_specialization(x, i);
                function = ASR::down_cast<ASR::Function_t>(procedure);
                require_id(generic &&
                        ASRUtils::trait_requirement_specialization_matches(*generic, *function) &&
                        ASRUtils::get_FunctionType(function)->m_is_restriction &&
                        ASRUtils::get_FunctionType(function)->m_deftype ==
                            ASR::deftypeType::Interface &&
                        function->n_body == 0,
                    "asr.verify.trait_constraint.generic_specialization",
                    "A specialization of a generic requirement must be its bodyless "
                    "function with the type arguments it records");
                std::vector<std::pair<ASR::ttype_t*, ASR::symbol_t*>> types;
                bool recorded_types = generic &&
                    ASRUtils::trait_requirement_type_arguments(*generic, *function, types);
                if (recorded_types) {
                    std::string evidence = ASRUtils::trait_requirement_evidence_mismatch(
                        *generic, types, x.m_requirements[i].m_evidence,
                        x.m_requirements[i].n_evidence);
                    require_id(evidence.empty(),
                        "asr.verify.trait_constraint.generic_evidence",
                        "A specialization of a generic requirement must record the "
                        "nominal evidence of its concrete type arguments: " + evidence);
                }
                for (size_t j = 0; recorded_types && j < i; j++) {
                    if (ASRUtils::trait_requirement_specialization(x, j) != generic) continue;
                    auto *other = ASR::down_cast<ASR::Function_t>(
                        ASRUtils::symbol_get_past_external(x.m_requirements[j].m_procedure));
                    std::vector<std::pair<ASR::ttype_t*, ASR::symbol_t*>> recorded;
                    bool same = ASRUtils::trait_requirement_type_arguments(
                        *generic, *other, recorded) && recorded.size() == types.size();
                    for (size_t k = 0; same && k < types.size(); k++) {
                        same = ASRUtils::trait_type_argument_equal(recorded[k], types[k]);
                    }
                    // The same type arguments checked with other conformances
                    // are a distinct specialization.
                    same = same && ASRUtils::trait_evidence_equal(
                        x.m_requirements[i].m_evidence, x.m_requirements[i].n_evidence,
                        x.m_requirements[j].m_evidence, x.m_requirements[j].n_evidence);
                    require_id(!same,
                        "asr.verify.trait_constraint.generic_specialization",
                        "A generic requirement must not repeat a specialization");
                }
            } else {
                require_id(x.m_requirements[i].n_evidence == 0,
                    "asr.verify.trait_constraint.generic_evidence",
                    "Only a specialization of a generic requirement records evidence");
                require_id(required_members.insert(member).second,
                    "asr.verify.trait_constraint.member_is_unique",
                    "TraitConstraint must not repeat an original member");
            }
            if (message && !specialization) {
                require_id(ASR::is_a<ASR::Template_t>(*procedure),
                    "asr.verify.trait_constraint.generic_requirement",
                    "The requirement of a generic trait method must be a generic requirement");
                auto *generic = ASR::down_cast<ASR::Template_t>(procedure);
                auto mismatch = ASRUtils::trait_generic_requirement_mismatch(*message, *generic);
                require_id(mismatch.empty(),
                    "asr.verify.trait_constraint.generic_requirement",
                    "A generic requirement must copy its generic trait method: " + mismatch);
                // Fresh binders cannot capture a binder of an enclosing generic.
                for (size_t j = 0; j < generic->n_args; j++) {
                    for (SymbolTable *scope = x.m_parent_symtab; scope; scope = scope->parent) {
                        for (const auto &entry : scope->get_scope()) {
                            if (!ASR::is_a<ASR::TraitConstraint_t>(*entry.second)) continue;
                            auto *binder = ASRUtils::symbol_get_past_external(
                                ASR::down_cast<ASR::TraitConstraint_t>(entry.second)->m_parameter);
                            require_id(!binder || std::string(ASRUtils::symbol_name(binder))
                                    != generic->m_args[j],
                                "asr.verify.trait_constraint.generic_requirement",
                                "A generic requirement's type parameters must be fresh");
                        }
                    }
                }
                function = ASRUtils::trait_method_function(procedure);
                require_id(function && ASRUtils::get_FunctionType(function)->m_is_restriction &&
                        ASRUtils::get_FunctionType(function)->m_deftype ==
                            ASR::deftypeType::Interface &&
                        function->n_body == 0,
                    "asr.verify.trait_constraint.generic_requirement",
                    "A generic requirement's function must be a bodyless restriction");
            } else if (!message) {
                function = ASR::down_cast<ASR::Function_t>(procedure);
            }
            if (!specialization) {
                auto check_associated = [&](ASR::expr_t *formal, ASR::expr_t *actual) {
                    auto *declaration = ASRUtils::trait_associated_type(formal);
                    if (!declaration) return;
                    auto found = effective.find(declaration);
                    require_id(found != effective.end() &&
                            ASRUtils::trait_type_argument_equal(found->second,
                                ASRUtils::trait_associated_actual(actual)),
                        "asr.verify.trait_constraint.associated_signature",
                        "Requirements must share the binder's mapped associated types");
                };
                auto args = ASRUtils::trait_compared_arguments(*method);
                size_t offset = ASRUtils::trait_member_operation(member) ? 0 : 1;
                require_id(function->n_args == args.size() + offset,
                    "asr.verify.trait_constraint.associated_signature",
                    "A normalized requirement must preserve its ordinary arguments");
                for (size_t j = 0; j < args.size(); j++) {
                    check_associated(method->m_args[args[j]], function->m_args[j + offset]);
                }
                if (method->m_return_var && function->m_return_var) {
                    check_associated(method->m_return_var, function->m_return_var);
                }
            }
            if (ASRUtils::trait_member_operation(member)) {
                // No receiver: the constraint's parameter stands for itself.
                std::string binder = ASR::down_cast<ASR::TypeParameter_t>(
                    ASRUtils::symbol_type(parameter))->m_param;
                auto of_binder = [&](ASR::expr_t *value) {
                    ASR::ttype_t *type = ASRUtils::extract_type(ASRUtils::expr_type(value));
                    return !ASR::is_a<ASR::TypeParameter_t>(*type) ||
                        std::string(ASR::down_cast<ASR::TypeParameter_t>(type)->m_param) ==
                            binder || std::any_of(associated.begin(), associated.end(),
                                [&](const auto &entry) {
                                    return ASRUtils::trait_type_parameter(value) == entry.second;
                                });
                };
                bool binds = !function->m_return_var || of_binder(function->m_return_var);
                for (size_t j = 0; j < function->n_args; j++) {
                    binds = binds && of_binder(function->m_args[j]);
                }
                require_id(binds, "asr.verify.trait_constraint.operation_binder",
                    "An initializer or operator requirement takes the constraint's "
                    "parameter for itself");
                continue;
            }
            ASR::expr_t *receiver = function->n_args ? function->m_args[0] : nullptr;
            require_id(receiver && ASR::is_a<ASR::Var_t>(*receiver) &&
                    ASR::down_cast<ASR::Var_t>(receiver)->m_v &&
                    ASR::is_a<ASR::Variable_t>(
                        *ASR::down_cast<ASR::Var_t>(receiver)->m_v),
                "asr.verify.trait_constraint.receiver_is_variable",
                "A normalized requirement must have a receiver variable");
            auto *self = ASRUtils::EXPR2VAR(receiver);
            // The message's explicit receiver keeps its marker and intent; a
            // message without one is sent through a read-only argument.
            auto *declared = method ? ASRUtils::trait_message_receiver_variable(*method)
                : nullptr;
            require_id(self->m_type && ASR::is_a<ASR::TypeParameter_t>(*self->m_type) &&
                    self->m_intent == (declared ? declared->m_intent : ASR::intentType::In) &&
                    ASRUtils::is_trait_receiver_dummy(*self) == bool(declared) &&
                    self->m_presence == ASR::presenceType::Required &&
                    !self->m_value_attr && !self->m_type_declaration &&
                    std::string(ASR::down_cast<ASR::TypeParameter_t>(
                        self->m_type)->m_param) ==
                        ASR::down_cast<ASR::TypeParameter_t>(
                            ASRUtils::symbol_type(parameter))->m_param,
                "asr.verify.trait_constraint.receiver_matches_parameter",
                "A normalized receiver must be the constraint's type parameter with the "
                "intent of its message's receiver");
            if (specialization) continue;
            // Corresponding messages, or the same operation, of the
            // constraints of one parameter share a requirement; overloaded
            // generic messages (E6) do not correspond.
            bool operation = ASRUtils::trait_member_operation(member) != nullptr;
            auto &callables = trait_callables[std::make_pair(parameter, operation
                ? std::string(ASRUtils::symbol_name(member))
                : ASRUtils::trait_message_name(member))];
            for (const auto &[other, other_procedure] : callables) {
                require_id(other_procedure == procedure || (!operation &&
                        !ASRUtils::trait_messages_correspond(
                            *ASRUtils::trait_method_function(other),
                            *ASRUtils::trait_method_function(member))),
                    "asr.verify.trait_constraint.callable_is_coalesced",
                    "Corresponding requirements of one parameter must share a normalized "
                    "procedure");
            }
            callables.push_back({member, procedure});
        }
        require_id(required_members.size() == trait_members.size(),
            "asr.verify.trait_constraint.requirements_complete",
            "TraitConstraint requirements must cover every original trait member");
    }

    void visit_TraitImplementation(const TraitImplementation_t &x) {
        require(x.m_name != nullptr,
            "The TraitImplementation::m_name cannot be nullptr");
        require(x.m_parent_symtab != nullptr,
            "TraitImplementation::m_parent_symtab cannot be nullptr");
        require(x.m_parent_symtab->get_symbol(std::string(x.m_name)) != nullptr,
            "TraitImplementation '" + std::string(x.m_name) +
            "' not found in parent_symtab symbol table");
        ASR::symbol_t *impl_scope_owner = nullptr;
        if (x.m_parent_symtab->asr_owner != nullptr &&
                ASR::is_a<ASR::symbol_t>(*x.m_parent_symtab->asr_owner)) {
            impl_scope_owner = ASR::down_cast<ASR::symbol_t>(x.m_parent_symtab->asr_owner);
        }
        // A generic derived type's package (or one of its conditional
        // extensions) owns the conformances its definition adopts.
        ASR::Template_t *package = impl_scope_owner
            ? ASRUtils::generic_type_package(impl_scope_owner) : nullptr;
        if (!package && impl_scope_owner &&
                ASR::is_a<ASR::GenericTypeExtension_t>(*impl_scope_owner)) {
            ASR::symbol_t *ext_owner = ASRUtils::get_asr_owner(impl_scope_owner);
            package = ext_owner ? ASRUtils::generic_type_package(ext_owner) : nullptr;
        }
        require_id(impl_scope_owner != nullptr &&
                (ASR::is_a<ASR::Module_t>(*impl_scope_owner) ||
                 ASR::is_a<ASR::Program_t>(*impl_scope_owner) ||
                 (package && x.m_type_declaration == &ASRUtils::generic_type_definition(
                    *package)->base)),
            "asr.verify.trait_implementation.scope_is_module",
            "TraitImplementation must be declared in a module or program scope, or in "
            "the package of the generic type it implements");
        symbol_t *symtab_sym = x.m_parent_symtab->get_symbol(std::string(x.m_name));
        const symbol_t *current_sym = &x.base;
        require(symtab_sym == current_sym,
            "TraitImplementation's parent symbol table does not point to it");
        require(id_symtab_map.find(x.m_parent_symtab->counter) != id_symtab_map.end(),
            "TraitImplementation::m_parent_symtab must be present in the ASR ("
                + std::string(x.m_name) + ")");
        require(x.m_implementing_type != nullptr,
            "TraitImplementation::m_implementing_type cannot be nullptr");
        require_id(!ASR::is_a<ASR::TypeParameter_t>(*x.m_implementing_type),
            "asr.verify.trait_implementation.type_is_concrete",
            "TraitImplementation implementing type must be concrete");
        if (!check_external) {
            visit_ttype(*x.m_implementing_type);
            return;
        }
        if (ASR::is_a<ASR::StructType_t>(*x.m_implementing_type)) {
            require_id(x.m_type_declaration != nullptr &&
                    ASR::is_a<ASR::Struct_t>(
                        *ASRUtils::symbol_get_past_external(x.m_type_declaration)),
                "asr.verify.trait_implementation.nominal_type_required",
                "a derived-type conformance must identify its nominal type");
        } else {
            require_id(x.m_type_declaration == nullptr &&
                    type_set_member_type(x.m_implementing_type),
                "asr.verify.trait_implementation.intrinsic_type",
                "An intrinsic conformance requires a scalar intrinsic type and no nominal declaration");
        }
        ASR::symbol_t *trait = check_external
            ? ASRUtils::symbol_get_past_external(x.m_trait) : x.m_trait;
        require_id(trait != nullptr && ASR::is_a<ASR::Trait_t>(*trait),
            "asr.verify.trait_implementation.trait_is_trait",
            "TraitImplementation trait must be a Trait, not " +
                std::string(x.m_trait ? ASRUtils::symbol_type_name(*x.m_trait) : "<null>"));
        require_id(ASR::down_cast<ASR::Trait_t>(trait)->m_kind ==
                ASR::trait_kindType::UniversalTrait,
            "asr.verify.trait_implementation.not_type_set",
            "An intrinsic type set cannot be manually implemented");
        visit_ttype(*x.m_implementing_type);
        auto hierarchy = verify_trait_hierarchy(
            *ASR::down_cast<ASR::Trait_t>(trait), x.base.base.loc);
        std::set<ASR::symbol_t*> trait_members(
            hierarchy.members.begin(), hierarchy.members.end());
        std::set<ASR::symbol_t*> bound_members;
        std::map<std::string, std::vector<std::pair<ASR::symbol_t*,
            const ASR::trait_binding_t*>>> methods;
        // Initializer and operator requirements are identified by their
        // operation and signature; distinct overloads of an operator are
        // different requirements whatever their generated names.
        std::vector<const ASR::trait_binding_t*> operations;
        for (size_t i = 0; i < x.n_bindings; i++) {
            visit_trait_binding(x.m_bindings[i]);
            ASR::symbol_t *member = check_external
                ? ASRUtils::symbol_get_past_external(x.m_bindings[i].m_member)
                : x.m_bindings[i].m_member;
            require_id(member != nullptr &&
                    ASRUtils::trait_method_function(member) != nullptr,
                "asr.verify.trait_implementation.member_is_function",
                "TraitImplementation binding member must be an ordinary or generic procedure");
            std::string member_name = ASRUtils::symbol_name(member);
            require(bound_members.insert(member).second,
                "TraitImplementation member '" + member_name +
                "' appears more than once");
            require_id(trait_members.count(member) > 0,
                "asr.verify.trait_implementation.member_belongs_to_trait",
                "TraitImplementation binding member '" + member_name +
                "' does not belong to the trait");
            const ASR::trait_binding_t *previous = nullptr;
            if (auto *operation = ASRUtils::trait_member_operation(member)) {
                auto *required = ASRUtils::trait_method_function(member);
                for (auto *other : operations) {
                    ASR::symbol_t *other_member =
                        ASRUtils::symbol_get_past_external(other->m_member);
                    if (ASRUtils::same_trait_operation(
                                *ASRUtils::trait_member_operation(other_member), *operation) &&
                            ASRUtils::trait_operation_signatures_equal(
                                *ASRUtils::trait_method_function(other_member), *required)) {
                        previous = other;
                        break;
                    }
                }
                operations.push_back(&x.m_bindings[i]);
            } else {
                // Corresponding messages are one requirement; overloaded
                // generic messages (E6) do not correspond.
                auto &known = methods[ASRUtils::trait_message_name(member)];
                for (const auto &[other, binding] : known) {
                    if (ASRUtils::trait_messages_correspond(
                            *ASRUtils::trait_method_function(other),
                            *ASRUtils::trait_method_function(member))) {
                        previous = binding;
                        break;
                    }
                }
                known.push_back({member, &x.m_bindings[i]});
            }
            require_id(!previous || ASRUtils::trait_bindings_equal(
                    *previous, x.m_bindings[i]),
                "asr.verify.trait_implementation.coalesced_binding_agrees",
                "Equivalent inherited methods must have the same procedure and receiver binding");
        }
        require(bound_members.size() == trait_members.size(),
            "TraitImplementation bindings must cover each trait member exactly once");
        // Every binding infers the same type for each associated type.
        ASRUtils::TraitAssociatedTypes associated;
        for (size_t i = 0; i < x.n_bindings; i++) {
            verify_trait_binding(x.m_type_declaration, x.m_bindings[i], false,
                x.m_implementing_type, &associated);
        }
    }

    Function_t *verify_runtime_trait_procedure(symbol_t *reference,
            const Location &loc, const std::string &code) {
        auto *procedure = ASRUtils::trait_method_function(reference);
        require_with_loc_id(procedure != nullptr,
            code, "A runtime trait procedure reference must name a function", loc);
        require_with_loc_id(procedure->m_name && procedure->m_symtab &&
                procedure->m_symtab->parent && procedure->m_function_signature &&
                ASR::is_a<FunctionType_t>(*procedure->m_function_signature) &&
                (!procedure->n_args || procedure->m_args),
            "asr.verify.trait_procedure.signature",
            "A runtime trait procedure requires a scope, signature and argument declarations", loc);
        for (size_t i = 0; i < procedure->n_args; i++) {
            auto *arg = procedure->m_args[i];
            auto *variable = arg && ASR::is_a<Var_t>(*arg)
                ? ASRUtils::symbol_get_past_external(ASR::down_cast<Var_t>(arg)->m_v)
                : nullptr;
            require_with_loc_id(variable && ASR::is_a<Variable_t>(*variable) &&
                    ASRUtils::symbol_name(variable) && typed_expr_type(arg),
                "asr.verify.trait_procedure.argument",
                "A runtime trait procedure argument must name a typed variable", loc);
        }
        require_with_loc_id(!procedure->m_return_var ||
                typed_expr_type(procedure->m_return_var),
            "asr.verify.trait_procedure.result",
            "A runtime trait function requires a typed result", loc);
        return procedure;
    }

    // Whether a result of type `type` crosses a runtime slot as the last
    // explicit dummy that subroutine_from_function makes of it: a character,
    // an array, an allocatable or a derived-type result.
    static bool lowered_trait_result(ttype_t *type) {
        return ASRUtils::is_character(*type) || ASRUtils::is_array(type) ||
            ASRUtils::is_allocatable(type) ||
            ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(type));
    }

    // `procedure`, which has the signature of `message` after `offset`
    // leading arguments, such as a runtime slot, as `message` declares it,
    // once the lowering passes have changed `procedure`: subroutine_from_function
    // makes a character result its last explicit dummy, and
    // string_length_arguments appends a hidden length for each character
    // dummy passed with one, which a closed member type gives `procedure`
    // but not its generic message. The form keeps the explicit dummies and
    // the hidden lengths that `message` has as well, and has the lowered
    // result as its result.
    struct TraitDeclaredForm {
        Function_t procedure{};
        std::vector<expr_t*> args;
    };

    bool trait_declared_form(const Function_t &message, const Function_t &procedure,
            size_t offset, TraitDeclaredForm &form) const {
        // The message's explicit receiver is the leading argument of
        // `procedure`, one of its `offset` leading arguments.
        size_t receiver = ASRUtils::trait_message_receiver(message);
        size_t n_receiver = receiver < message.n_args ? 1 : 0;
        size_t n_message = explicit_argument_count(message) - n_receiver;
        size_t n_procedure = explicit_argument_count(procedure);
        expr_t *result = procedure.m_return_var;
        if (message.m_return_var && !result && n_procedure == n_message + offset + 1) {
            result = procedure.m_args[--n_procedure];
            auto *lowered = result && ASR::is_a<Var_t>(*result)
                ? ASRUtils::symbol_get_past_external(ASR::down_cast<Var_t>(result)->m_v)
                : nullptr;
            if (!lowered || !ASR::is_a<Variable_t>(*lowered) ||
                    ASR::down_cast<Variable_t>(lowered)->m_intent != intentType::Out ||
                    !lowered_trait_result(ASR::down_cast<Variable_t>(lowered)->m_type)) {
                return false;
            }
        }
        if (n_procedure != n_message + offset) return false;
        auto message_lengths = hidden_string_lengths(message);
        auto procedure_lengths = hidden_string_lengths(procedure);
        if (message_lengths.size() != message.n_args - explicit_argument_count(message)) {
            return false;
        }
        form.args.assign(procedure.m_args, procedure.m_args + n_procedure);
        for (const auto &length : message_lengths) {
            size_t position = length.first > receiver ? length.first - n_receiver
                : length.first;
            auto other = procedure_lengths.find(position + offset);
            if (other == procedure_lengths.end()) return false;
            for (size_t i = n_procedure; i < procedure.n_args; i++) {
                auto *arg = procedure.m_args[i];
                if (arg && ASR::is_a<Var_t>(*arg) && ASRUtils::symbol_get_past_external(
                        ASR::down_cast<Var_t>(arg)->m_v) == other->second) {
                    form.args.push_back(arg);
                }
            }
        }
        if (form.args.size() != message.n_args - n_receiver + offset) return false;
        form.procedure = procedure;
        form.procedure.m_args = form.args.data();
        form.procedure.n_args = form.args.size();
        form.procedure.m_return_var = result;
        return true;
    }

    Function_t *verify_runtime_trait_slot(const TraitRuntimeContract_t &contract,
            size_t index, const Location &loc) {
        require_with_loc_id(index < contract.n_slots && contract.m_slots,
            "asr.verify.trait_contract.complete",
            "A runtime contract must declare each referenced slot", loc);
        auto &slot = contract.m_slots[index];
        require_with_loc_id(slot.n_origins && slot.m_origins,
            "asr.verify.trait_contract.origins",
            "A callable slot must retain its nominal origins", loc);
        auto *procedure = verify_runtime_trait_procedure(slot.m_procedure, loc,
            "asr.verify.trait_contract.procedure");
        require_with_loc_id(procedure->m_symtab->parent == contract.m_symtab,
            "asr.verify.trait_contract.procedure",
            "A callable slot must own its normalized interface", loc);
        require_with_loc_id(procedure->n_args > 0 &&
                ASR::is_a<TraitObjectType_t>(*typed_expr_type(procedure->m_args[0])) &&
                ASRUtils::symbol_get_past_external(ASR::down_cast<TraitObjectType_t>(
                    typed_expr_type(procedure->m_args[0]))->m_contract) == &contract.base &&
                ASRUtils::EXPR2VAR(procedure->m_args[0])->m_intent ==
                    ASRUtils::trait_dispatch_intent(
                        ASRUtils::trait_member_receiver_intent(slot.m_origins[0])) &&
                !ASRUtils::is_trait_receiver_dummy(*ASRUtils::EXPR2VAR(procedure->m_args[0])) &&
                ASRUtils::get_FunctionType(procedure)->m_deftype == deftypeType::Interface &&
                !ASRUtils::get_FunctionType(procedure)->m_is_restriction &&
                procedure->n_body == 0,
            "asr.verify.trait_contract.receiver",
            "A callable interface must take its view first, read-only unless its message's "
            "receiver has intent(inout) or intent(out)", loc);
        for (size_t i = 0; i < slot.n_origins; i++) {
            auto *method = ASRUtils::trait_method_function(slot.m_origins[i]);
            auto *generic = method ? ASRUtils::trait_method_template(*method) : nullptr;
            require_with_loc_id(!slot.n_type_arguments ||
                    (slot.m_type_arguments && generic &&
                     !ASRUtils::trait_member_tuples(*generic).empty()),
                "asr.verify.trait_contract.type_arguments",
                "Only a member slot of a closed generic message has type arguments", loc);
            if (generic && slot.n_type_arguments) {
                verify_runtime_trait_procedure(slot.m_origins[i], loc,
                    "asr.verify.trait_contract.origin");
                TraitDeclaredForm form;
                require_with_loc_id(ASRUtils::runtime_trait_method_supported(*method) &&
                        trait_declared_form(*method, *procedure, 1, form) &&
                        ASRUtils::trait_member_signature_matches(*method,
                            form.procedure, slot.m_type_arguments, slot.n_type_arguments, 1),
                    "asr.verify.trait_contract.member_signature",
                    "A member slot must instantiate its message at exactly its type arguments", loc);
            } else if (generic) {
                verify_runtime_trait_procedure(slot.m_origins[i], loc,
                    "asr.verify.trait_contract.origin");
                require_with_loc_id(ASRUtils::runtime_trait_method_supported(*method) &&
                        ASRUtils::trait_erased_signature_matches(*method, *procedure, 1),
                    "asr.verify.trait_contract.erased_signature",
                    "A generic slot must preserve its quantified nominal argument domains", loc);
            }
        }
        return procedure;
    }

    void verify_runtime_trait_adapter_receiver(const Function_t &procedure) {
        class ReceiverUse : public ASR::BaseWalkVisitor<ReceiverUse> {
        public:
            symbol_t *receiver;
            bool escapes = false;
            explicit ReceiverUse(symbol_t *receiver) : receiver(receiver) {}
            void visit_Var(const Var_t &x) {
                escapes |= ASRUtils::symbol_get_past_external(x.m_v) == receiver;
            }
            void visit_TraitReceiver(const TraitReceiver_t &x) {
                if (x.m_view && ASR::is_a<Var_t>(*x.m_view) &&
                        ASRUtils::symbol_get_past_external(
                            ASR::down_cast<Var_t>(x.m_view)->m_v) == receiver) return;
                ASR::BaseWalkVisitor<ReceiverUse>::visit_TraitReceiver(x);
            }
        } uses(&ASRUtils::EXPR2VAR(procedure.m_args[0])->base);
        for (const auto &entry : procedure.m_symtab->get_scope()) uses.visit_symbol(*entry.second);
        for (size_t i = 0; i < procedure.n_body; i++) uses.visit_stmt(*procedure.m_body[i]);
        require_with_loc_id(!uses.escapes,
            "asr.verify.trait_witness.receiver_prefix",
            "A transferable adapter may use only the concrete prefix of its erased receiver",
            procedure.base.base.loc);
    }

    TraitImplementation_t *verify_runtime_trait_evidence(const TraitWitness_t &witness,
            const Location &loc) {
        auto *contract_symbol = ASRUtils::symbol_get_past_external(witness.m_contract);
        auto *impl_symbol = ASRUtils::symbol_get_past_external(witness.m_implementation);
        bool polymorphic = witness.m_lifecycle.m_polymorphic;
        require_with_loc_id(contract_symbol && ASR::is_a<TraitRuntimeContract_t>(*contract_symbol) &&
                ((impl_symbol && ASR::is_a<TraitImplementation_t>(*impl_symbol) &&
                  !witness.n_components) || (!impl_symbol && witness.n_components &&
                  witness.m_components && !polymorphic) ||
                 (!impl_symbol && !witness.n_components && polymorphic)),
            "asr.verify.trait_witness.evidence",
            "A runtime witness requires a contract and nominal implementation", loc);
        auto *contract = ASR::down_cast<TraitRuntimeContract_t>(contract_symbol);
        TraitImplementation_t *implementation = nullptr;
        require_with_loc_id(!contract->n_slots || contract->m_slots,
            "asr.verify.trait_contract.complete",
            "A runtime contract must declare its slots", loc);
        require_with_loc_id(witness.n_procedures == contract->n_slots &&
                (!witness.n_procedures || (witness.m_procedures && witness.m_dependencies)) &&
                witness.n_dependencies == witness.n_procedures,
            "asr.verify.trait_witness.complete",
            "A runtime witness must implement and retain every slot", loc);
        auto *lifecycle = ASRUtils::symbol_get_past_external(
            witness.m_lifecycle.m_type_declaration);
        require_with_loc_id(lifecycle && ASR::is_a<Struct_t>(*lifecycle),
            "asr.verify.trait_witness.lifecycle",
            "A witness must retain its exact concrete nominal lifecycle", loc);
        if (polymorphic) {
            // The declared type of class objects conforms through a
            // conformance of its own or, when it has none (an abstract type),
            // through its nominal adoption; extensions keep both.
            require_with_loc_id(!contract->m_anonymous &&
                    !ASR::down_cast<Struct_t>(lifecycle)->m_is_sealed,
                "asr.verify.trait_witness.polymorphic",
                "A polymorphic witness proves a named contract for an extensible declared type",
                loc);
            auto *target = ASRUtils::symbol_get_past_external(contract->m_trait);
            bool provided = false;
            if (impl_symbol) {
                implementation = ASR::down_cast<TraitImplementation_t>(impl_symbol);
                require_with_loc_id(lifecycle == ASRUtils::symbol_get_past_external(
                        implementation->m_type_declaration),
                    "asr.verify.trait_witness.lifecycle",
                    "A polymorphic witness must retain the conformance of its declared type", loc);
                auto *origin = ASRUtils::symbol_get_past_external(implementation->m_trait);
                if (origin && ASR::is_a<Trait_t>(*origin)) {
                    for (auto *trait : verify_trait_hierarchy(
                            *ASR::down_cast<Trait_t>(origin), loc).traits) {
                        provided |= &trait->base == target;
                    }
                }
            } else {
                auto *declaration = ASR::down_cast<Struct_t>(lifecycle);
                for (size_t i = 0; i < declaration->n_trait_obligations; i++) {
                    auto *obligation = ASRUtils::symbol_get_past_external(
                        declaration->m_trait_obligations[i]);
                    if (!obligation || !ASR::is_a<Trait_t>(*obligation)) continue;
                    for (auto *trait : verify_trait_hierarchy(
                            *ASR::down_cast<Trait_t>(obligation), loc).traits) {
                        provided |= &trait->base == target;
                    }
                }
            }
            require_with_loc_id(provided,
                "asr.verify.trait_witness.polymorphic_conformance",
                "A polymorphic witness's declared type must conform to its contract", loc);
            return implementation;
        }
        if (impl_symbol) {
            implementation = ASR::down_cast<TraitImplementation_t>(impl_symbol);
            require_with_loc_id(!implementation->n_bindings || implementation->m_bindings,
                "asr.verify.trait_witness.evidence",
                "A runtime implementation must declare its bindings", loc);
            require_with_loc_id(!contract->m_anonymous &&
                    lifecycle == ASRUtils::symbol_get_past_external(implementation->m_type_declaration),
                "asr.verify.trait_witness.lifecycle",
                "A nominal witness must retain its original implementation and lifecycle", loc);
        } else {
            require_with_loc_id(contract->m_anonymous && !witness.n_projections,
                "asr.verify.trait_witness.combination",
                "Only an anonymous contract composes independently selected witnesses", loc);
            auto requirements = ASRUtils::trait_contract_requirements(*contract);
            require_with_loc_id(witness.n_components == requirements.size(),
                "asr.verify.trait_witness.components",
                "A combination must retain evidence for every normalized nominal requirement", loc);
            for (size_t i = 0; i < witness.n_components; i++) {
                auto *symbol = ASRUtils::symbol_get_past_external(witness.m_components[i]);
                require_with_loc_id(symbol && ASR::is_a<TraitWitness_t>(*symbol),
                    "asr.verify.trait_witness.component_kind",
                    "Combination evidence must reference nominal witnesses", loc);
                auto *component = ASR::down_cast<TraitWitness_t>(symbol);
                require_with_loc_id(component->m_symtab && component->m_symtab->parent &&
                        component->m_implementation && !component->n_components &&
                        !component->m_lifecycle.m_polymorphic,
                    "asr.verify.trait_witness.component_kind",
                    "Combination components must be original nominal evidence, not recursive compositions", loc);
                auto *original = verify_runtime_trait_evidence(*component, loc);
                auto *provided = ASR::down_cast<TraitRuntimeContract_t>(
                    ASRUtils::symbol_get_past_external(component->m_contract));
                require_with_loc_id(!provided->m_anonymous &&
                        ASRUtils::symbol_get_past_external(provided->m_trait) == requirements[i] &&
                        ASRUtils::symbol_get_past_external(component->m_lifecycle.m_type_declaration) == lifecycle,
                    "asr.verify.trait_witness.component_origin",
                    "A component must prove its original nominal requirement for the same concrete payload", loc);
                if (!implementation) implementation = original;
            }
        }
        return implementation;
    }

    // An erased dummy or result of `formal` takes, at a call of `function`,
    // the type its dictionary argument describes: the implementing type of a
    // selected conformance, the caller's erased type of a forwarded
    // dictionary dummy, or a still-deferred binder inside a template.
    bool trait_erased_type_matches(const Function_t &function, ttype_t *formal,
            ttype_t *actual, call_arg_t *args, size_t n_args) {
        if (!formal || !actual || ASRUtils::extract_n_dims_from_ttype(formal) !=
                ASRUtils::extract_n_dims_from_ttype(actual)) return false;
        const char *parameter = ASRUtils::trait_erased_parameter(formal);
        auto *element = ASRUtils::extract_type(actual);
        for (size_t i = 0; parameter && i < function.n_args && i < n_args; i++) {
            auto *dummy = ASRUtils::expr_to_variable_or_null(function.m_args[i]);
            if (!dummy || !dummy->m_type || !ASR::is_a<TraitDictionaryType_t>(*dummy->m_type)) continue;
            auto *dictionary = ASR::down_cast<TraitDictionaryType_t>(dummy->m_type);
            if (!dictionary->m_parameter || std::string(parameter) != dictionary->m_parameter) continue;
            auto *value = args[i].m_value;
            if (!value) return false;
            if (auto *concrete = ASRUtils::trait_dictionary_value_type(value)) {
                return ASRUtils::types_equal(element, ASRUtils::extract_type(concrete),
                    nullptr, nullptr);
            }
            if (ASR::is_a<TraitDeferredDictionary_t>(*value)) {
                auto *constraint = ASRUtils::symbol_get_past_external(
                    ASR::down_cast<TraitDeferredDictionary_t>(value)->m_constraint);
                return constraint && ASR::is_a<TraitConstraint_t>(*constraint) &&
                    ASR::is_a<TypeParameter_t>(*element) &&
                    std::string(ASR::down_cast<TypeParameter_t>(element)->m_param) ==
                        ASRUtils::symbol_name(ASRUtils::symbol_get_past_external(
                            ASR::down_cast<TraitConstraint_t>(constraint)->m_parameter));
            }
            auto *forwarded = typed_expr_type(value);
            if (!ASR::is_a<Var_t>(*value) || !forwarded ||
                    !ASR::is_a<TraitDictionaryType_t>(*forwarded) ||
                    !ASR::down_cast<TraitDictionaryType_t>(forwarded)->m_parameter) return false;
            return ASR::is_a<TraitErasedType_t>(*element) &&
                std::string(ASR::down_cast<TraitErasedType_t>(element)->m_parameter) ==
                    ASR::down_cast<TraitDictionaryType_t>(forwarded)->m_parameter;
        }
        return false;
    }

    // Erased values are bytes only a dictionary describes: no intrinsic,
    // input/output or typed temporary may take them as an operand.
    void verify_trait_erased_operands(expr_t **values, size_t n_values, const char *what) {
        for (size_t i = 0; i < n_values; i++) {
            if (!values[i]) continue;
            require_with_loc_id(!ASRUtils::is_trait_erased(typed_expr_type(values[i])),
                "asr.verify.trait_erased.operand",
                std::string("An erased value cannot be an operand of ") + what,
                values[i]->base.loc);
        }
    }

    void visit_TraitErasedType(const TraitErasedType_t &x) {
        if (_inside_template) return;
        auto *owner = ASRUtils::trait_erased_owner(current_symtab);
        require_id(x.m_parameter && owner &&
                ASRUtils::trait_dictionary_dummy(*owner, x.m_parameter),
            "asr.verify.trait_erased.dictionary",
            "An erased value requires its procedure's dictionary dummy for its parameter");
    }

    void visit_TraitDictionaryType(const TraitDictionaryType_t &x) {
        require_id(x.m_contract && symtab_in_scope(current_symtab, x.m_contract),
            "asr.verify.trait_dictionary.contract_in_scope",
            "A dictionary must reference a visible dictionary contract");
        if (!check_external) return;
        auto *contract = ASRUtils::symbol_get_past_external(x.m_contract);
        require_id(contract && ASR::is_a<TraitDictionaryContract_t>(*contract),
            "asr.verify.trait_dictionary.contract",
            "A dictionary type must reference a dictionary contract");
    }

    void visit_GenericTypeExtension(const GenericTypeExtension_t &x) {
        require_id(x.m_name && x.m_symtab && x.m_symtab->parent == current_symtab &&
                x.m_symtab->asr_owner == (ASR::asr_t*)&x &&
                current_symtab->get_symbol(x.m_name) == &x.base &&
                !id_symtab_map.count(x.m_symtab->counter),
            "asr.verify.generic_type_extension.scope",
            "A generic type extension must own a unique, correctly parented symbol table");
        ASR::symbol_t *owner = current_symtab->asr_owner &&
                ASR::is_a<ASR::symbol_t>(*current_symtab->asr_owner)
            ? ASR::down_cast<ASR::symbol_t>(current_symtab->asr_owner) : nullptr;
        require_id(owner && ASRUtils::generic_type_package(owner) != nullptr,
            "asr.verify.generic_type_extension.owner",
            "A generic type extension must belong to a generic type package");
        for (size_t i = 0; i < x.n_bindings; i++) {
            const auto &binding = x.m_bindings[i];
            require_id(binding.m_name != nullptr && binding.m_proc_name != nullptr &&
                    binding.m_proc != nullptr &&
                    (!binding.m_is_nopass || binding.m_self_argument == nullptr),
                "asr.verify.generic_type_extension.binding",
                "A generic type extension binding must name a procedure and omit self_argument when nopass");
        }
        SymbolTable *parent = current_symtab;
        current_symtab = x.m_symtab;
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        for (auto &a : x.m_symtab->get_scope()) {
            this->visit_symbol(*a.second);
        }
        current_symtab = parent;
    }

    void visit_TraitDictionaryContract(const TraitDictionaryContract_t &x) {
        require_id(x.m_name && x.m_symtab && x.m_symtab->parent == current_symtab &&
                x.m_symtab->asr_owner == (ASR::asr_t*)&x &&
                current_symtab->get_symbol(x.m_name) == &x.base &&
                !id_symtab_map.count(x.m_symtab->counter),
            "asr.verify.trait_dictionary_contract.scope",
            "A dictionary contract must own a unique, correctly parented symbol table");
        require_id(x.m_trait && symtab_in_scope(current_symtab, x.m_trait),
            "asr.verify.trait_dictionary_contract.trait",
            "A dictionary contract must reference its visible trait");
        auto *parent = current_symtab;
        current_symtab = x.m_symtab;
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        if (check_external) {
            auto *trait = ASRUtils::symbol_get_past_external(x.m_trait);
            require_id(trait && ASR::is_a<Trait_t>(*trait) &&
                    ASR::down_cast<Trait_t>(trait)->m_kind == trait_kindType::UniversalTrait &&
                    ASRUtils::symbol_parent_symtab(trait) == parent &&
                    ASRUtils::trait_dictionary_contract(trait) == &x,
                "asr.verify.trait_dictionary_contract.owner",
                "A dictionary contract is the unique layout of a universal trait, "
                "in the trait's scope");
            for (size_t i = 0; i < x.n_slots; i++) {
                auto *procedure = ASRUtils::symbol_get_past_external(x.m_slots[i].m_procedure);
                require_id(procedure && ASR::is_a<Function_t>(*procedure) &&
                        ASRUtils::symbol_parent_symtab(procedure) == x.m_symtab &&
                        x.m_slots[i].n_origins && x.m_slots[i].m_origins &&
                        !x.m_slots[i].n_type_arguments,
                    "asr.verify.trait_dictionary_contract.slot",
                    "A dictionary slot is an interface of the contract with its origins");
                auto *function = ASR::down_cast<Function_t>(procedure);
                auto *first = function->n_args ? ASRUtils::expr_to_variable_or_null(
                    function->m_args[0]) : nullptr;
                require_id(first && first->m_type &&
                        ASR::is_a<TraitDictionaryType_t>(*first->m_type) &&
                        ASRUtils::symbol_get_past_external(ASR::down_cast<TraitDictionaryType_t>(
                            first->m_type)->m_contract) == &x.base &&
                        ASR::down_cast<TraitDictionaryType_t>(first->m_type)->m_parameter,
                    "asr.verify.trait_dictionary_contract.dictionary",
                    "A dictionary slot takes its own contract's dictionary first");
            }
        }
        for (auto &entry : current_symtab->get_scope()) visit_symbol(*entry.second);
        current_symtab = parent;
    }

    void visit_TraitDictionary(const TraitDictionary_t &x) {
        require_id(x.m_name && x.m_symtab && x.m_symtab->parent == current_symtab &&
                x.m_symtab->asr_owner == (ASR::asr_t*)&x &&
                current_symtab->get_symbol(x.m_name) == &x.base &&
                !id_symtab_map.count(x.m_symtab->counter),
            "asr.verify.trait_dictionary.scope",
            "A conformance dictionary must own a unique, correctly parented symbol table");
        require_id(x.m_contract && x.m_implementation &&
                symtab_in_scope(current_symtab, x.m_contract) &&
                symtab_in_scope(current_symtab, x.m_implementation),
            "asr.verify.trait_dictionary.fields",
            "A conformance dictionary references its visible contract and conformance");
        auto *parent = current_symtab;
        current_symtab = x.m_symtab;
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        if (check_external) {
            auto *contract = ASRUtils::symbol_get_past_external(x.m_contract);
            auto *implementation = ASRUtils::symbol_get_past_external(x.m_implementation);
            require_id(contract && ASR::is_a<TraitDictionaryContract_t>(*contract) &&
                    implementation && ASR::is_a<TraitImplementation_t>(*implementation) &&
                    ASR::down_cast<TraitImplementation_t>(implementation)->m_parent_symtab == parent,
                "asr.verify.trait_dictionary.owner",
                "A conformance's dictionary belongs to the conformance's own scope");
            auto *layout = ASR::down_cast<TraitDictionaryContract_t>(contract);
            require_id(x.n_procedures == layout->n_slots && (!x.n_procedures || x.m_procedures),
                "asr.verify.trait_dictionary.complete",
                "A conformance dictionary has one adapter per contract slot");
            for (size_t i = 0; i < x.n_procedures; i++) {
                auto *procedure = ASRUtils::symbol_get_past_external(x.m_procedures[i]);
                auto *slot = ASRUtils::symbol_get_past_external(layout->m_slots[i].m_procedure);
                require_id(procedure && ASR::is_a<Function_t>(*procedure) &&
                        ASRUtils::symbol_parent_symtab(procedure) == x.m_symtab &&
                        slot && ASR::is_a<Function_t>(*slot) &&
                        ASR::down_cast<Function_t>(procedure)->n_args ==
                            ASR::down_cast<Function_t>(slot)->n_args &&
                        bool(ASR::down_cast<Function_t>(procedure)->m_return_var) ==
                            bool(ASR::down_cast<Function_t>(slot)->m_return_var),
                    "asr.verify.trait_dictionary.adapter",
                    "A dictionary adapter implements its slot's interface");
            }
        }
        for (auto &entry : current_symtab->get_scope()) visit_symbol(*entry.second);
        current_symtab = parent;
    }

    void visit_TraitDictionaryValue(const TraitDictionaryValue_t &x) {
        require_id(x.m_dictionary && symtab_in_scope(current_symtab, x.m_dictionary) &&
                x.m_type && ASR::is_a<TraitDictionaryType_t>(*x.m_type),
            "asr.verify.trait_dictionary_value.fields",
            "A dictionary value references a visible conformance dictionary");
        visit_ttype(*x.m_type);
        if (!check_external) return;
        auto *dictionary = ASRUtils::symbol_get_past_external(x.m_dictionary);
        require_id(dictionary && ASR::is_a<TraitDictionary_t>(*dictionary) &&
                ASRUtils::symbol_get_past_external(
                    ASR::down_cast<TraitDictionary_t>(dictionary)->m_contract) ==
                ASRUtils::symbol_get_past_external(
                    ASR::down_cast<TraitDictionaryType_t>(x.m_type)->m_contract),
            "asr.verify.trait_dictionary_value.contract",
            "A dictionary value has its dictionary's contract");
    }

    void visit_TraitDescriptor(const TraitDescriptor_t &x) {
        require_id(x.m_contract && symtab_in_scope(current_symtab, x.m_contract) &&
                x.m_type && ASR::is_a<TraitDescriptorType_t>(*x.m_type),
            "asr.verify.trait_descriptor.fields",
            "A trait descriptor names a visible runtime contract");
        if (!check_external) return;
        auto *contract = ASRUtils::symbol_get_past_external(x.m_contract);
        if (ASRUtils::trait_parameter_binder(contract)) {
            require_id(_inside_template,
                "asr.verify.trait_descriptor.trait_parameter",
                "The descriptor of a trait parameter may exist only within its generic");
            return;
        }
        require_id(ASR::is_a<TraitRuntimeContract_t>(*contract) &&
                !ASR::down_cast<TraitRuntimeContract_t>(contract)->m_anonymous,
            "asr.verify.trait_descriptor.contract",
            "A trait descriptor describes one named trait");
    }

    void visit_TraitDescriptorName(const TraitDescriptorName_t &x) {
        auto *descriptor = x.m_descriptor ? typed_expr_type(x.m_descriptor) : nullptr;
        require_id(descriptor && ASR::is_a<TraitDescriptorType_t>(*descriptor) &&
                x.m_type && ASRUtils::is_character(*x.m_type),
            "asr.verify.trait_descriptor_name.fields",
            "The name of a trait descriptor is a character value read from a descriptor");
        visit_expr(*x.m_descriptor);
    }

    void visit_TraitDeferredDictionary(const TraitDeferredDictionary_t &x) {
        require_id(_inside_template,
            "asr.verify.trait_deferred_dictionary.scope",
            "A deferred dictionary may exist only within a checked generic definition");
        require_id(x.m_constraint && x.m_type && ASR::is_a<TraitDictionaryType_t>(*x.m_type),
            "asr.verify.trait_deferred_dictionary.fields",
            "A deferred dictionary names its binder's constraint and dictionary contract");
        visit_ttype(*x.m_type);
    }

    void visit_TraitRecover(const TraitRecover_t &x) {
        require_id(x.m_value && x.m_dictionary && x.m_type &&
                ASR::is_a<TraitErasedType_t>(*typed_expr_type(x.m_value)),
            "asr.verify.trait_recover.fields",
            "Recovery reads a concrete value from erased storage");
        bool adapter = false;
        for (auto *scope = current_symtab; scope; scope = scope->parent) {
            if (scope->asr_owner && ASR::is_a<ASR::symbol_t>(*scope->asr_owner) &&
                    ASR::down_cast<ASR::symbol_t>(scope->asr_owner) ==
                        ASRUtils::symbol_get_past_external(x.m_dictionary)) adapter = true;
        }
        require_id(adapter,
            "asr.verify.trait_recover.adapter",
            "Only a dictionary's own adapters may recover its concrete values");
        BaseWalkVisitor<VerifyVisitor>::visit_TraitRecover(x);
    }

    void visit_TraitObjectType(const TraitObjectType_t &x) {
        require_id(x.m_contract && symtab_in_scope(current_symtab, x.m_contract),
            "asr.verify.trait_view.contract_in_scope",
            "A trait view must reference a visible runtime contract");
        if (!check_external) return;
        auto *symbol = ASRUtils::symbol_get_past_external(x.m_contract);
        if (ASRUtils::trait_parameter_binder(symbol)) {
            // class(P) of a trait parameter, only within its generic.
            require_id(_inside_template,
                "asr.verify.trait_view.trait_parameter",
                "A trait object of a trait parameter may exist only within its generic");
            return;
        }
        if (auto *descriptor = ASRUtils::trait_descriptor_variable(symbol)) {
            // class(P) of an erased entry (In dummy) or erased generic derived
            // type / method (Local descriptor loaded from self).
            require_id((descriptor->m_intent == intentType::In ||
                        descriptor->m_intent == intentType::Local) &&
                    ASRUtils::trait_descriptor_parameter(*descriptor),
                "asr.verify.trait_view.descriptor",
                "A trait object of an erased trait parameter must name the descriptor "
                "dummy of its entry");
            return;
        }
        require_id(symbol && ASR::is_a<TraitRuntimeContract_t>(*symbol),
            "asr.verify.trait_view.contract",
            "A trait view must reference a runtime contract");
        auto *trait = ASRUtils::symbol_get_past_external(
            ASR::down_cast<TraitRuntimeContract_t>(symbol)->m_trait);
        require_id(trait && ASR::is_a<Trait_t>(*trait) &&
                ASR::down_cast<Trait_t>(trait)->m_kind == trait_kindType::UniversalTrait,
            "asr.verify.trait_view.universal",
            "Only a universal trait may be a runtime view");
    }

    void visit_TraitOwnerList(const TraitOwnerList_t &x) {
        require_id(x.m_contract && symtab_in_scope(current_symtab, x.m_contract),
            "asr.verify.trait_results.contract_in_scope",
            "Retained trait results must reference a visible runtime contract");
        if (check_external) {
            auto *contract = ASRUtils::symbol_get_past_external(x.m_contract);
            require_id(contract && ASR::is_a<TraitRuntimeContract_t>(*contract),
                "asr.verify.trait_results.contract",
                "Retained trait results require a runtime contract");
        }
    }

    void visit_TraitRetain(const TraitRetain_t &x) {
        require_id(x.m_storage && x.m_owner &&
                ASR::is_a<Var_t>(*x.m_storage) && ASR::is_a<Var_t>(*x.m_owner) &&
                ASR::down_cast<Var_t>(x.m_storage)->m_v &&
                ASR::down_cast<Var_t>(x.m_owner)->m_v &&
                ASR::is_a<Variable_t>(*ASR::down_cast<Var_t>(x.m_storage)->m_v) &&
                ASR::is_a<Variable_t>(*ASR::down_cast<Var_t>(x.m_owner)->m_v),
            "asr.verify.trait_results.variables",
            "Trait retention requires a local store and an owning temporary");
        auto *storage = ASRUtils::EXPR2VAR(x.m_storage);
        auto *owner = ASRUtils::EXPR2VAR(x.m_owner);
        require_id(ASR::is_a<TraitOwnerList_t>(*storage->m_type) &&
                ASRUtils::is_trait_owner(owner->m_type) &&
                owner->m_intent == intentType::Local &&
                owner->m_storage == storage_typeType::Default &&
                !owner->m_target_attr &&
                owner->m_parent_symtab == storage->m_parent_symtab,
            "asr.verify.trait_results.ownership",
            "Trait retention moves a non-target local owner into its own scope's store");
        if (check_external) {
            auto *contract = ASRUtils::symbol_get_past_external(
                ASR::down_cast<TraitOwnerList_t>(storage->m_type)->m_contract);
            require_id(ASRUtils::trait_contracts_equal(
                    contract, &ASRUtils::trait_runtime_contract(owner->m_type)->base),
                "asr.verify.trait_results.contract_matches",
                "Retained owners must have the store's declared contract");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_TraitRetain(x);
    }

    void visit_TraitRuntimeContract(const TraitRuntimeContract_t &x) {
        require_id(x.m_name && x.m_symtab && x.m_symtab->parent == current_symtab &&
                x.m_symtab->asr_owner == (ASR::asr_t*)&x &&
                current_symtab->get_symbol(x.m_name) == &x.base &&
                !id_symtab_map.count(x.m_symtab->counter),
            "asr.verify.trait_contract.scope",
            "A runtime contract must own a unique, correctly parented symbol table");
        require_id(x.m_trait && symtab_in_scope(current_symtab, x.m_trait),
            "asr.verify.trait_contract.trait_in_scope",
            "A runtime contract must reference its visible nominal trait");
        auto *parent = current_symtab;
        current_symtab = x.m_symtab;
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        if (check_external) {
            auto *trait_symbol = ASRUtils::symbol_get_past_external(x.m_trait);
            require_id(trait_symbol && ASR::is_a<Trait_t>(*trait_symbol) &&
                    ASR::down_cast<Trait_t>(trait_symbol)->m_kind == trait_kindType::UniversalTrait &&
                    ASRUtils::symbol_parent_symtab(trait_symbol) == parent,
                "asr.verify.trait_contract.nominal_owner",
                "A runtime contract belongs to its universal trait's defining scope");
            require_id(!ASRUtils::trait_has_associated_types(
                    *ASR::down_cast<Trait_t>(trait_symbol)),
                "asr.verify.trait_contract.associated_types",
                "A trait with associated types is a generic constraint only and has no "
                "runtime contract");
            for (const auto &entry : parent->get_scope()) {
                if (entry.second == &x.base ||
                        !ASR::is_a<TraitRuntimeContract_t>(*entry.second)) continue;
                require_id(ASRUtils::symbol_get_past_external(
                        ASR::down_cast<TraitRuntimeContract_t>(entry.second)->m_trait) != trait_symbol,
                    "asr.verify.trait_contract.unique",
                    "A nominal trait has exactly one canonical runtime contract");
            }
            auto hierarchy = verify_trait_hierarchy(
                *ASR::down_cast<Trait_t>(trait_symbol), x.base.base.loc);
            if (x.m_anonymous) {
                auto *trait = ASR::down_cast<Trait_t>(trait_symbol);
                auto requirements = ASRUtils::trait_contract_requirements(x);
                require_id(trait->m_access == accessType::Private &&
                        trait->m_symtab->get_scope().empty() && requirements.size() >= 2 &&
                        ASRUtils::normalized_trait_requirements(requirements) == requirements,
                    "asr.verify.trait_contract.combination",
                    "An anonymous contract is a canonical antichain of original nominal traits");
                for (auto *required : requirements) {
                    auto *contract = ASRUtils::trait_runtime_contract(required);
                    require_id(contract && !contract->m_anonymous,
                        "asr.verify.trait_contract.nominal_requirements",
                        "Anonymous combinations retain original nominal contracts, not synthetic names");
                }
            }
            std::vector<std::vector<symbol_t*>> expected;
            require_id(ASRUtils::trait_runtime_view_admissible(*ASR::down_cast<Trait_t>(trait_symbol)),
                "asr.verify.trait_contract.view_admissible",
                "A runtime contract belongs to a trait whose requirements without a "
                "receiver are initializers and whose messages do not use itself");
            for (auto *member : hierarchy.members) {
                // An initializer is required for conformance but is not
                // callable through an object: it has no slot.
                if (ASRUtils::trait_member_is_initializer(member)) continue;
                size_t family = expected.size();
                for (size_t i = 0; i < expected.size(); i++) {
                    if (ASRUtils::trait_same_slot_family(expected[i][0], member)) {
                        family = i;
                        break;
                    }
                }
                if (family == expected.size()) expected.emplace_back();
                expected[family].push_back(member);
            }
            // A callable whose generic binders are all closed has one slot per
            // member tuple; any other callable has exactly one slot.
            std::vector<std::pair<size_t, std::vector<ttype_t*>>> layout;
            for (size_t i = 0; i < expected.size(); i++) {
                auto *method = ASRUtils::trait_method_function(expected[i][0]);
                auto *generic = method ? ASRUtils::trait_method_template(*method) : nullptr;
                auto tuples = generic ? ASRUtils::trait_member_tuples(*generic)
                    : std::vector<std::vector<ttype_t*>>();
                if (tuples.empty()) layout.push_back({i, {}});
                for (auto &tuple : tuples) layout.push_back({i, tuple});
            }
            require_id(x.n_slots == layout.size() && (!x.n_slots || x.m_slots),
                "asr.verify.trait_contract.complete",
                "A runtime contract must have one slot for each canonical callable and closed member tuple");
            for (size_t i = 0; i < x.n_slots; i++) {
                auto &slot = x.m_slots[i];
                auto &origins = expected[layout[i].first];
                require_id(slot.n_origins == origins.size() && slot.m_origins,
                    "asr.verify.trait_contract.origins",
                    "A callable slot must retain every nominal origin exactly once");
                require_id(ASRUtils::trait_type_arguments_equal(slot.m_type_arguments,
                        slot.n_type_arguments, layout[i].second.data(), layout[i].second.size()),
                    "asr.verify.trait_contract.member_slots",
                    "Member slots must cover each closed member tuple once in binder and declaration order");
                auto *procedure = verify_runtime_trait_slot(x, i, x.base.base.loc);
                for (size_t j = 0; j < slot.n_origins; j++) {
                    auto *origin = ASRUtils::symbol_get_past_external(slot.m_origins[j]);
                    require_id(origin == origins[j] &&
                            symtab_in_scope(current_symtab, slot.m_origins[j]),
                        "asr.verify.trait_contract.origin_order",
                        "Runtime slot origins must follow the canonical trait hierarchy");
                    auto *method = ASRUtils::trait_method_function(origin);
                    auto receivers = ASRUtils::trait_receiver_mismatch(
                        *ASRUtils::trait_method_function(origins[0]), *method);
                    require_id(receivers.difference == ASRUtils::TraitMethodDifference::None,
                        "asr.verify.trait_contract.receiver",
                        "The origins of a runtime slot must agree on their receivers: " +
                            receivers.message);
                    if (!ASRUtils::trait_method_template(*method)) {
                        // The slot surface is part of the contract: a view
                        // argument, for example, is a bare intent(in) or
                        // intent(inout) view, never an owner or a pointer.
                        require_id(ASRUtils::runtime_trait_method_supported(*method),
                            "asr.verify.trait_contract.surface",
                            "A runtime slot's message must have a supported runtime signature");
                        TraitDeclaredForm form;
                        auto mismatch = trait_declared_form(*method, *procedure, 1, form)
                            ? ASRUtils::trait_method_mismatch(*method, form.procedure, 0, 1)
                            : ASRUtils::TraitMethodMismatch{ASRUtils::TraitMethodDifference::Arguments,
                                "argument counts differ"};
                        require_id(mismatch.difference == ASRUtils::TraitMethodDifference::None,
                            "asr.verify.trait_contract.signature",
                            "A runtime slot must preserve its message signature: " + mismatch.message);
                    }
                }
            }
        }
        for (auto &entry : current_symtab->get_scope()) visit_symbol(*entry.second);
        current_symtab = parent;
    }

    // A closed generic's provider-owned entry: the checked template at exactly
    // one member tuple, unique per generic and tuple in its provider scope.
    void verify_trait_member_entry(const TraitErasure_t &x, Template_t &generic,
            const Function_t &original, const Function_t &entry, SymbolTable &provider) {
        std::vector<ttype_t*> members;
        for (size_t i = 0; i < x.n_parameters; i++) {
            auto &parameter = x.m_parameters[i];
            auto *binder = generic.m_symtab->get_symbol(generic.m_args[i]);
            require_id(parameter.m_parameter && parameter.m_member && !parameter.m_contract &&
                    !parameter.n_operations && symtab_in_scope(current_symtab, parameter.m_parameter) &&
                    ASRUtils::symbol_get_past_external(parameter.m_parameter) == binder,
                "asr.verify.trait_erasure.member",
                "A closed binder is substituted by exactly its member type, without nominal evidence");
            members.push_back(parameter.m_member);
        }
        bool declared = false;
        for (auto &tuple : ASRUtils::trait_member_tuples(generic)) {
            declared |= ASRUtils::trait_type_arguments_equal(tuple.data(), tuple.size(),
                members.data(), members.size());
        }
        require_id(declared,
            "asr.verify.trait_erasure.member",
            "A member entry must instantiate a declared member of each closed binder");
        TraitDeclaredForm form;
        require_id(ASRUtils::symbol_parent_symtab(&entry.base) == current_symtab &&
                ASRUtils::get_FunctionType(entry)->m_deftype == deftypeType::Implementation &&
                trait_declared_form(original, entry, 0, form) &&
                ASRUtils::trait_member_signature_matches(original, form.procedure,
                    members.data(), members.size()),
            "asr.verify.trait_erasure.member_signature",
            "A member entry must preserve its template's signature at exactly its members");
        require_id(ASRUtils::trait_erasure(generic, &provider, members.data(), members.size()) == &x,
            "asr.verify.trait_erasure.unique",
            "A provider owns at most one entry per generic and member tuple");
    }

    void visit_TraitErasure(const TraitErasure_t &x) {
        require_id(x.m_name && x.m_symtab && x.m_symtab->parent == current_symtab &&
                x.m_symtab->asr_owner == (ASR::asr_t*)&x &&
                current_symtab->get_symbol(x.m_name) == &x.base &&
                !id_symtab_map.count(x.m_symtab->counter),
            "asr.verify.trait_erasure.scope",
            "A generic erasure must own a unique provider scope");
        require_id(x.m_generic && symtab_in_scope(current_symtab, x.m_generic) &&
                x.m_procedure && x.m_parameters,
            "asr.verify.trait_erasure.fields",
            "An erasure must retain its checked template, entry and binder substitutions");
        auto *parent = current_symtab;
        current_symtab = x.m_symtab;
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        if (check_external) {
            auto *definition = ASRUtils::symbol_get_past_external(x.m_generic);
            require_id(definition && ASR::is_a<Template_t>(*definition),
                "asr.verify.trait_erasure.generic",
                "An erased entry must originate in a checked template");
            auto *generic = ASR::down_cast<Template_t>(definition);
            require_id(!parent->asr_owner || !ASR::is_a<ASR::symbol_t>(*parent->asr_owner) ||
                    !ASR::is_a<Program_t>(*ASR::down_cast<ASR::symbol_t>(parent->asr_owner)) ||
                    (ASRUtils::program_generic_instance_method(*generic, parent) &&
                        !ASRUtils::program_generic_instance_captures(&generic->base, parent)),
                "asr.verify.trait_witness.program_owner",
                "A program's generic entry must instantiate a method copy, capturing no "
                "program variable, of a generic type instance the program owns and binds "
                "at runtime");
            auto *original = verify_runtime_trait_procedure(definition, x.base.base.loc,
                "asr.verify.trait_erasure.original");
            auto *entry = verify_runtime_trait_procedure(x.m_procedure, x.base.base.loc,
                "asr.verify.trait_erasure.entry");
            require_id(x.n_parameters == generic->n_args,
                "asr.verify.trait_erasure.parameters",
                "Erasure must retain exactly one substitution per scoped binder");
            if (!ASRUtils::trait_member_tuples(*generic).empty()) {
                verify_trait_member_entry(x, *generic, *original, *entry, *parent);
                for (const auto &item : current_symtab->get_scope()) visit_symbol(*item.second);
                current_symtab = parent;
                return;
            }
            require_id(ASRUtils::symbol_parent_symtab(&entry->base) == current_symtab &&
                    ASRUtils::get_FunctionType(entry)->m_deftype == deftypeType::Implementation &&
                    ASRUtils::trait_erased_signature_matches(*original, *entry),
                "asr.verify.trait_erasure.signature",
                "The reusable entry must preserve its template's arguments and erase only checked scalar binders");
            for (size_t i = 0; i < x.n_parameters; i++) {
                auto &parameter = x.m_parameters[i];
                auto *trait_binder = generic->m_symtab->get_symbol(generic->m_args[i]);
                if (ASRUtils::trait_parameter_binder(trait_binder)) {
                    // A trait parameter is passed as its descriptor (E10).
                    require_id(parameter.m_parameter && !parameter.m_contract &&
                            !parameter.m_member && !parameter.n_operations &&
                            ASRUtils::symbol_get_past_external(parameter.m_parameter) ==
                                trait_binder &&
                            ASRUtils::trait_descriptor_dummy(*entry, generic->m_args[i]),
                        "asr.verify.trait_erasure.parameter_identity",
                        "A trait parameter keeps its scope and the entry's descriptor dummy");
                    continue;
                }
                if (ASRUtils::conformance_parameter_binder(trait_binder)) {
                    // `P :: U`: type(U) is erased to class(P). No descriptor of its own.
                    require_id(parameter.m_parameter && !parameter.m_contract &&
                            !parameter.m_member && !parameter.n_operations &&
                            ASRUtils::symbol_get_past_external(parameter.m_parameter) ==
                                trait_binder,
                        "asr.verify.trait_erasure.parameter_identity",
                        "A conformance parameter keeps its scope and is erased as class(P)");
                    continue;
                }
                require_id(parameter.m_parameter && parameter.m_contract && !parameter.m_member &&
                        symtab_in_scope(current_symtab, parameter.m_parameter) &&
                        symtab_in_scope(current_symtab, parameter.m_contract) &&
                        (!parameter.n_operations || parameter.m_operations),
                    "asr.verify.trait_erasure.parameter_fields",
                    "Erased binders require visible nominal type and operation evidence");
                auto *binder = generic->m_symtab->get_symbol(generic->m_args[i]);
                if (auto *dictionary = ASRUtils::trait_parameter_dictionary(binder)) {
                    // A dictionary binder's requirements are calls through its
                    // dictionary's slots, not operation wrappers.
                    require_id(ASRUtils::symbol_get_past_external(parameter.m_parameter) == binder &&
                            ASRUtils::symbol_get_past_external(parameter.m_contract) ==
                                &dictionary->base && !parameter.n_operations &&
                            ASRUtils::trait_dictionary_dummy(*entry, generic->m_args[i]),
                        "asr.verify.trait_erasure.parameter_identity",
                        "A dictionary binder keeps its scope, its protocol's dictionary "
                        "contract and the entry's dictionary dummy");
                    continue;
                }
                auto *contract = ASRUtils::trait_parameter_contract(binder);
                require_id(binder && contract &&
                        ASRUtils::symbol_get_past_external(parameter.m_parameter) == binder &&
                        ASRUtils::symbol_get_past_external(parameter.m_contract) == &contract->base,
                    "asr.verify.trait_erasure.parameter_identity",
                    "An erased binder must preserve its original scope and exact nominal domain");
                std::map<symbol_t*, symbol_t*> required;
                for (const auto &item : generic->m_symtab->get_scope()) {
                    if (!ASR::is_a<TraitConstraint_t>(*item.second)) continue;
                    auto *constraint = ASR::down_cast<TraitConstraint_t>(item.second);
                    if (ASRUtils::symbol_get_past_external(constraint->m_parameter) != binder) continue;
                    for (size_t j = 0; j < constraint->n_requirements; j++) {
                        auto &operation = constraint->m_requirements[j];
                        required.emplace(ASRUtils::symbol_get_past_external(operation.m_procedure),
                            ASRUtils::symbol_get_past_external(operation.m_member));
                    }
                }
                require_id(parameter.n_operations == required.size(),
                    "asr.verify.trait_erasure.operations",
                    "Erasure must supply every checked operation exactly once");
                std::set<symbol_t*> seen;
                for (size_t j = 0; j < parameter.n_operations; j++) {
                    auto &operation = parameter.m_operations[j];
                    auto *requirement = ASRUtils::symbol_get_past_external(operation.m_requirement);
                    require_id(requirement && required.count(requirement) &&
                            seen.insert(requirement).second &&
                            symtab_in_scope(current_symtab, operation.m_requirement),
                        "asr.verify.trait_erasure.operation_identity",
                        "Erased operations must refer to the binder's checked requirements");
                    auto *wrapper = verify_runtime_trait_procedure(operation.m_procedure,
                        operation.loc, "asr.verify.trait_erasure.operation");
                    size_t slot = contract->n_slots;
                    for (size_t k = 0; k < contract->n_slots; k++) {
                        for (size_t m = 0; m < contract->m_slots[k].n_origins; m++) {
                            if (ASRUtils::symbol_get_past_external(contract->m_slots[k].m_origins[m]) ==
                                    required.at(requirement)) slot = k;
                        }
                    }
                    require_id(slot < contract->n_slots &&
                            ASRUtils::symbol_parent_symtab(&wrapper->base) == current_symtab,
                        "asr.verify.trait_erasure.operation_slot",
                        "An erased operation wrapper must select its proved nominal slot");
                    auto comparable = *wrapper;
                    auto signature = *ASRUtils::get_FunctionType(wrapper);
                    if (signature.m_abi == abiType::ExternalUndefined) signature.m_abi = abiType::Source;
                    comparable.m_function_signature = &signature.base;
                    auto mismatch = ASRUtils::trait_method_mismatch(
                        *verify_runtime_trait_slot(*contract, slot, operation.loc), comparable,
                        0, 0, true);
                    require_id(mismatch.difference == ASRUtils::TraitMethodDifference::None,
                        "asr.verify.trait_erasure.operation_signature",
                        "An erased operation must preserve its runtime slot signature");
                    if (ASRUtils::get_FunctionType(wrapper)->m_abi == abiType::ExternalUndefined &&
                            wrapper->n_body == 0) continue;
                    require_id(wrapper->n_body == 1 && wrapper->m_body,
                        "asr.verify.trait_erasure.operation_body",
                        "An erased operation wrapper must contain one checked indirect call");
                    TraitFunctionCall_t *function_call = nullptr;
                    TraitSubroutineCall_t *subroutine_call = nullptr;
                    if (wrapper->m_return_var && ASR::is_a<Assignment_t>(*wrapper->m_body[0])) {
                        auto *assignment = ASR::down_cast<Assignment_t>(wrapper->m_body[0]);
                        require_id(same_variable(assignment->m_target, wrapper->m_return_var) &&
                                assignment->m_value && ASR::is_a<TraitFunctionCall_t>(*assignment->m_value),
                            "asr.verify.trait_erasure.operation_body",
                            "An erased operation must return its selected indirect call");
                        function_call = ASR::down_cast<TraitFunctionCall_t>(assignment->m_value);
                    } else if (!wrapper->m_return_var &&
                            ASR::is_a<TraitSubroutineCall_t>(*wrapper->m_body[0])) {
                        subroutine_call = ASR::down_cast<TraitSubroutineCall_t>(wrapper->m_body[0]);
                    }
                    require_id(function_call || subroutine_call,
                        "asr.verify.trait_erasure.operation_body",
                        "Erased operation wrappers must use explicit dynamic dispatch");
                    auto *args = function_call ? function_call->m_args : subroutine_call->m_args;
                    size_t nargs = function_call ? function_call->n_args : subroutine_call->n_args;
                    int64_t index = function_call ? function_call->m_slot : subroutine_call->m_slot;
                    require_id(index == (int64_t)slot && nargs == wrapper->n_args && args,
                        "asr.verify.trait_erasure.operation_body",
                        "An erased operation must forward all of its own arguments in order");
                    for (size_t k = 0; k < nargs; k++) {
                        require_id(same_variable(args[k].m_value, wrapper->m_args[k]),
                            "asr.verify.trait_erasure.operation_body",
                            "An erased operation must borrow the supplied actual view, not provider storage");
                    }
                }
            }
        }
        for (const auto &entry : current_symtab->get_scope()) visit_symbol(*entry.second);
        current_symtab = parent;
    }

    void visit_TraitWitness(const TraitWitness_t &x) {
        require_id(x.m_abi == abiType::Source || x.m_abi == abiType::ExternalUndefined,
            "asr.verify.trait_witness.linkage",
            "A runtime witness is either a provider definition or an imported declaration");
        require_id(x.m_name && x.m_symtab && x.m_symtab->parent == current_symtab &&
                x.m_symtab->asr_owner == (ASR::asr_t*)&x &&
                current_symtab->get_symbol(x.m_name) == &x.base &&
                !id_symtab_map.count(x.m_symtab->counter),
            "asr.verify.trait_witness.scope",
            "A runtime witness must own a unique scope in its defining conformance module");
        require_id(x.m_contract &&
                (x.m_implementation || x.n_components || x.m_lifecycle.m_polymorphic) &&
                symtab_in_scope(current_symtab, x.m_contract) &&
                (!x.m_implementation || symtab_in_scope(current_symtab, x.m_implementation)) &&
                x.m_lifecycle.m_type_declaration &&
                symtab_in_scope(current_symtab, x.m_lifecycle.m_type_declaration),
            "asr.verify.trait_witness.evidence_in_scope",
            "A runtime witness must reference visible contract and implementation evidence");
        require_id(!x.n_projections || x.m_projections,
            "asr.verify.trait_witness.projections",
            "A witness must retain its declared parent projection references");
        require_id(!x.n_components || x.m_components,
            "asr.verify.trait_witness.components",
            "Combination witnesses must retain their original component references");
        for (size_t i = 0; i < x.n_projections; i++) {
            auto *reference = x.m_projections[i];
            require_id(reference && (ASR::is_a<TraitWitness_t>(*reference) ||
                    ASR::is_a<ExternalSymbol_t>(*reference)),
                "asr.verify.trait_witness.projection_kind",
                "A parent projection must name a runtime witness");
            auto *scope = ASR::is_a<TraitWitness_t>(*reference)
                ? ASR::down_cast<TraitWitness_t>(reference)->m_symtab
                : ASR::down_cast<ExternalSymbol_t>(reference)->m_parent_symtab;
            require_id(scope && (ASR::is_a<ExternalSymbol_t>(*reference) || scope->parent) &&
                    symtab_in_scope(current_symtab, reference),
                "asr.verify.trait_witness.projection_in_scope",
                "A parent witness must be visible from its provider");
        }
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        auto visit_adapters = [&]() {
            auto *parent = current_symtab;
            current_symtab = x.m_symtab;
            for (auto &entry : current_symtab->get_scope()) visit_symbol(*entry.second);
            current_symtab = parent;
        };
        if (!check_external) {
            visit_adapters();
            return;
        }
        auto *implementation = verify_runtime_trait_evidence(x, x.base.base.loc);
        auto *contract = ASR::down_cast<TraitRuntimeContract_t>(
            ASRUtils::symbol_get_past_external(x.m_contract));
        if (x.m_lifecycle.m_polymorphic) {
            verify_polymorphic_trait_witness(x, implementation, *contract);
            visit_adapters();
            return;
        }
        // A program owns the generic entries of a conformance only for a
        // generic type instance it owns, through the procedure copies it owns,
        // when every conformance its type arguments use is a module's or,
        // recursively, such a conformance of the program; the copies capture
        // no program variable.
        bool generic_bindings = false, captures = false;
        for (size_t i = 0; x.m_implementation && implementation && i < contract->n_slots; i++) {
            auto *binding = contract->m_slots[i].n_origins ? ASRUtils::find_trait_binding(
                *implementation, contract->m_slots[i].m_origins[0]) : nullptr;
            auto *procedure = binding
                ? ASRUtils::trait_method_function(binding->m_procedure) : nullptr;
            generic_bindings |= procedure && ASRUtils::trait_method_template(*procedure);
            captures |= procedure && ASRUtils::program_generic_instance_captures(
                &procedure->base, current_symtab);
        }
        require_id(!generic_bindings || !current_symtab->asr_owner ||
                !ASR::is_a<ASR::symbol_t>(*current_symtab->asr_owner) ||
                !ASR::is_a<Program_t>(*ASR::down_cast<ASR::symbol_t>(current_symtab->asr_owner)) ||
                (ASRUtils::program_generic_instance_conformance(*implementation, contract) &&
                    !captures),
            "asr.verify.trait_witness.program_owner",
            "A program's runtime witness of generic bindings must belong to the "
            "conformance of a generic type instance the program owns, through "
            "procedure copies it owns that capture no program variable, and every "
            "conformance its type arguments use must be a module's or such a "
            "conformance of the program");
        for (size_t i = 0; i < x.n_components; i++) {
            require_id(symtab_in_scope(current_symtab, x.m_components[i]),
                "asr.verify.trait_witness.component_in_scope",
                "Original combination witnesses must be visible at concrete construction");
        }
        auto *origin = ASRUtils::symbol_get_past_external(implementation->m_trait);
        auto *target = ASRUtils::symbol_get_past_external(contract->m_trait);
        require_id(origin && target && ASR::is_a<Trait_t>(*origin) &&
                ASR::is_a<Trait_t>(*target),
            "asr.verify.trait_witness.conformance_origin",
            "A runtime witness must retain resolved nominal trait declarations");
        auto hierarchy = verify_trait_hierarchy(*ASR::down_cast<Trait_t>(origin),
            x.base.base.loc);
        bool provided = false;
        for (auto *trait : hierarchy.traits) provided |= &trait->base == target;
        require_id(contract->m_anonymous ||
                (implementation->m_parent_symtab == current_symtab && provided),
            "asr.verify.trait_witness.conformance_origin",
            "A runtime witness must preserve its original conformance and a guaranteed contract");
        auto *trait = ASR::down_cast<Trait_t>(target);
        require_id(x.n_projections == (contract->m_anonymous ? 0 : trait->n_parents),
            "asr.verify.trait_witness.projections",
            "A witness must retain every direct parent view in declaration order");
        for (size_t i = 0; i < x.n_projections; i++) {
            auto *reference = ASRUtils::symbol_get_past_external(x.m_projections[i]);
            require_id(reference && ASR::is_a<TraitWitness_t>(*reference),
                "asr.verify.trait_witness.projection_kind",
                "A parent projection must name a runtime witness");
            auto *parent = ASR::down_cast<TraitWitness_t>(reference);
            auto *parent_contract = ASRUtils::symbol_get_past_external(parent->m_contract);
            require_id(parent_contract && ASR::is_a<TraitRuntimeContract_t>(*parent_contract),
                "asr.verify.trait_witness.projection_contract",
                "A parent witness requires a runtime contract");
            require_id(ASRUtils::symbol_get_past_external(
                        ASR::down_cast<TraitRuntimeContract_t>(parent_contract)->m_trait) ==
                    ASRUtils::symbol_get_past_external(trait->m_parents[i]) &&
                    ASRUtils::symbol_get_past_external(parent->m_implementation) ==
                        &implementation->base &&
                    parent->m_symtab && parent->m_symtab->parent == current_symtab &&
                    parent->m_abi == x.m_abi &&
                    ASRUtils::symbol_get_past_external(parent->m_lifecycle.m_type_declaration) ==
                        ASRUtils::symbol_get_past_external(x.m_lifecycle.m_type_declaration),
                "asr.verify.trait_witness.projection_origin",
                "A projection must retain the parent's contract, selected implementation and lifecycle");
        }
        std::set<symbol_t*> procedures;
        for (size_t i = 0; i < x.n_procedures; i++) {
            auto *procedure = verify_runtime_trait_procedure(x.m_procedures[i],
                x.base.base.loc, "asr.verify.trait_witness.unique_procedure");
            auto *symbol = &procedure->base;
            require_id(ASRUtils::symbol_parent_symtab(symbol) == x.m_symtab &&
                    x.m_symtab->get_symbol(ASRUtils::symbol_name(symbol)) == symbol &&
                    procedures.insert(symbol).second,
                "asr.verify.trait_witness.unique_procedure",
                "Every runtime slot requires its own provider-owned typed adapter");
            require_id(x.m_dependencies[i] &&
                    std::string(x.m_dependencies[i]) == procedure->m_name &&
                    ASRUtils::get_FunctionType(procedure)->m_deftype == deftypeType::Implementation,
                "asr.verify.trait_witness.dependency",
                "A witness slot must retain its executable adapter dependency");
            auto signature = *ASRUtils::get_FunctionType(procedure);
            // Imported definitions keep their ordinary ABI but have unavailable bodies.
            if (signature.m_abi == abiType::ExternalUndefined) signature.m_abi = abiType::Source;
            auto comparable = *procedure;
            comparable.m_function_signature = &signature.base;
            auto *slot_procedure = verify_runtime_trait_slot(*contract, i, x.base.base.loc);
            auto mismatch = ASRUtils::trait_method_mismatch(*slot_procedure, comparable,
                0, 0, true);
            require_id(mismatch.difference == ASRUtils::TraitMethodDifference::None &&
                    ASRUtils::EXPR2VAR(procedure->m_args[0])->m_intent ==
                        ASRUtils::EXPR2VAR(slot_procedure->m_args[0])->m_intent,
                "asr.verify.trait_witness.signature",
                "A runtime witness adapter must match its slot: " + mismatch.message);
            verify_runtime_trait_adapter_receiver(*procedure);
            for (size_t j = 0; j < contract->m_slots[i].n_origins; j++) {
                TraitImplementation_t *selected = nullptr;
                auto *binding = ASRUtils::runtime_trait_binding(
                    x, contract->m_slots[i].m_origins[j], selected);
                require_id(binding != nullptr,
                    "asr.verify.trait_witness.origin_covered",
                    "A runtime witness must prove every nominal origin of a slot");
                verify_runtime_binding(*selected, *binding);
                if (contract->m_slots[i].n_type_arguments) {
                    auto *implemented = ASRUtils::trait_method_function(binding->m_procedure);
                    auto *generic = implemented
                        ? ASRUtils::trait_method_template(*implemented) : nullptr;
                    require_id(generic && ASRUtils::trait_erasure(*generic,
                            selected->m_parent_symtab, contract->m_slots[i].m_type_arguments,
                            contract->m_slots[i].n_type_arguments),
                        "asr.verify.trait_witness.member_entry",
                        "A member slot requires its provider's entry of the bound generic at that member");
                }
                TraitImplementation_t *first_implementation = nullptr;
                auto *first = ASRUtils::runtime_trait_binding(
                    x, contract->m_slots[i].m_origins[0], first_implementation);
                require_id(first && ASRUtils::trait_bindings_equal(*first, *binding),
                    "asr.verify.trait_witness.coalesced_binding",
                    "All independent origins of a combined callable must agree on procedure and receiver");
                for (size_t k = 0; k < x.n_components; k++) {
                    auto *component = ASR::down_cast<TraitWitness_t>(
                        ASRUtils::symbol_get_past_external(x.m_components[k]));
                    auto *other = ASRUtils::runtime_trait_binding(
                        *component, contract->m_slots[i].m_origins[j], selected);
                    require_id(!other || ASRUtils::trait_bindings_equal(*binding, *other),
                        "asr.verify.trait_witness.coalesced_binding",
                        "Overlapping selected combination evidence must agree");
                }
            }
        }
        visit_adapters();
    }

    // The type-bound procedure that `name` binds for declared type `type`,
    // found through its ancestors.
    StructMethodDeclaration_t *type_bound_procedure(symbol_t *type, const std::string &name) {
        std::set<symbol_t*> seen;
        for (type = ASRUtils::symbol_get_past_external(type);
                type && ASR::is_a<Struct_t>(*type) && seen.insert(type).second;) {
            auto *structure = ASR::down_cast<Struct_t>(type);
            if (auto *method = structure->m_symtab->get_symbol(name)) {
                method = ASRUtils::symbol_get_past_external(method);
                return ASR::is_a<StructMethodDeclaration_t>(*method)
                    ? ASR::down_cast<StructMethodDeclaration_t>(method) : nullptr;
            }
            type = ASRUtils::symbol_get_past_external(structure->m_parent);
        }
        return nullptr;
    }

    // A polymorphic witness, which a scope forming views of class(T)
    // objects owns: its parents are polymorphic witnesses of the same
    // evidence, and each adapter forwards its slot either through T's
    // type-bound binding of the message, dispatching on the recovered class
    // object, or to the procedure that T's conformance binds to it.
    void verify_polymorphic_trait_witness(const TraitWitness_t &x,
            TraitImplementation_t *implementation, const TraitRuntimeContract_t &contract) {
        auto *declaration = ASRUtils::symbol_get_past_external(x.m_lifecycle.m_type_declaration);
        auto *trait = ASR::down_cast<Trait_t>(ASRUtils::symbol_get_past_external(contract.m_trait));
        require_id(x.n_projections == trait->n_parents,
            "asr.verify.trait_witness.projections",
            "A witness must retain every direct parent view in declaration order");
        for (size_t i = 0; i < x.n_projections; i++) {
            auto *reference = ASRUtils::symbol_get_past_external(x.m_projections[i]);
            auto *parent = reference && ASR::is_a<TraitWitness_t>(*reference)
                ? ASR::down_cast<TraitWitness_t>(reference) : nullptr;
            auto *parent_contract = parent
                ? ASRUtils::symbol_get_past_external(parent->m_contract) : nullptr;
            require_id(parent && parent->m_lifecycle.m_polymorphic && parent_contract &&
                    ASR::is_a<TraitRuntimeContract_t>(*parent_contract) &&
                    ASRUtils::symbol_get_past_external(
                        ASR::down_cast<TraitRuntimeContract_t>(parent_contract)->m_trait) ==
                        ASRUtils::symbol_get_past_external(trait->m_parents[i]) &&
                    ASRUtils::symbol_get_past_external(parent->m_implementation) ==
                        ASRUtils::symbol_get_past_external(x.m_implementation) &&
                    parent->m_symtab && parent->m_symtab->parent == current_symtab &&
                    ASRUtils::symbol_get_past_external(
                        parent->m_lifecycle.m_type_declaration) == declaration,
                "asr.verify.trait_witness.projection_origin",
                "A projection must retain the parent's contract, selected implementation and lifecycle");
        }
        std::set<symbol_t*> procedures;
        for (size_t i = 0; i < x.n_procedures; i++) {
            auto *procedure = verify_runtime_trait_procedure(x.m_procedures[i],
                x.base.base.loc, "asr.verify.trait_witness.unique_procedure");
            auto *symbol = &procedure->base;
            require_id(ASRUtils::symbol_parent_symtab(symbol) == x.m_symtab &&
                    x.m_symtab->get_symbol(ASRUtils::symbol_name(symbol)) == symbol &&
                    procedures.insert(symbol).second,
                "asr.verify.trait_witness.unique_procedure",
                "Every runtime slot requires its own provider-owned typed adapter");
            require_id(x.m_dependencies[i] &&
                    std::string(x.m_dependencies[i]) == procedure->m_name &&
                    ASRUtils::get_FunctionType(procedure)->m_deftype == deftypeType::Implementation,
                "asr.verify.trait_witness.dependency",
                "A witness slot must retain its executable adapter dependency");
            auto signature = *ASRUtils::get_FunctionType(procedure);
            // Imported definitions keep their ordinary ABI but have unavailable bodies.
            bool imported = signature.m_abi == abiType::ExternalUndefined;
            if (imported) signature.m_abi = abiType::Source;
            auto comparable = *procedure;
            comparable.m_function_signature = &signature.base;
            auto *slot_procedure = verify_runtime_trait_slot(contract, i, x.base.base.loc);
            auto mismatch = ASRUtils::trait_method_mismatch(*slot_procedure, comparable,
                0, 0, true);
            require_id(mismatch.difference == ASRUtils::TraitMethodDifference::None &&
                    ASRUtils::EXPR2VAR(procedure->m_args[0])->m_intent ==
                        ASRUtils::EXPR2VAR(slot_procedure->m_args[0])->m_intent,
                "asr.verify.trait_witness.signature",
                "A runtime witness adapter must match its slot: " + mismatch.message);
            verify_runtime_trait_adapter_receiver(*procedure);
            auto &slot = contract.m_slots[i];
            require_id(!slot.n_type_arguments,
                "asr.verify.trait_witness.polymorphic_slot",
                "A polymorphic witness forwards only ordinary messages");
            const trait_binding_t *binding = nullptr;
            for (size_t j = 0; implementation && j < slot.n_origins; j++) {
                TraitImplementation_t *selected = nullptr;
                auto *bound = ASRUtils::runtime_trait_binding(x, slot.m_origins[j], selected);
                require_id(bound != nullptr,
                    "asr.verify.trait_witness.origin_covered",
                    "A runtime witness must prove every nominal origin of a slot");
                verify_runtime_binding(*selected, *bound);
                if (!binding) binding = bound;
            }
            auto *member = ASRUtils::trait_method_function(slot.m_origins[0]);
            auto *method = member ? type_bound_procedure(declaration, member->m_name) : nullptr;
            // The forwarding call: a dispatch through the declared type's
            // binding of the message on the recovered class object, or a
            // direct call of the procedure the conformance binds.
            class Calls : public ASR::BaseWalkVisitor<Calls> {
            public:
                std::vector<std::pair<symbol_t*, expr_t*>> calls;
                void visit_FunctionCall(const FunctionCall_t &call) {
                    calls.push_back({call.m_name, call.m_dt});
                    ASR::BaseWalkVisitor<Calls>::visit_FunctionCall(call);
                }
                void visit_SubroutineCall(const SubroutineCall_t &call) {
                    calls.push_back({call.m_name, call.m_dt});
                    ASR::BaseWalkVisitor<Calls>::visit_SubroutineCall(call);
                }
            } calls;
            for (size_t j = 0; j < procedure->n_body; j++) calls.visit_stmt(*procedure->m_body[j]);
            bool forwards = false;
            for (auto &call : calls.calls) {
                auto *callee = ASRUtils::symbol_get_past_external(call.first);
                bool receiver = call.second && ASR::is_a<TraitReceiver_t>(*call.second);
                bool dispatches = method && callee == &method->base && receiver &&
                    (!binding || (!method->m_is_deferred &&
                        ASRUtils::symbol_get_past_external(method->m_proc) ==
                            ASRUtils::symbol_get_past_external(binding->m_procedure)));
                bool direct = binding && !call.second &&
                    callee == ASRUtils::symbol_get_past_external(binding->m_procedure);
                require_id(!receiver || dispatches,
                    "asr.verify.trait_witness.polymorphic_dispatch",
                    "A polymorphic witness dispatches only through its declared type's "
                    "binding of the slot's message");
                forwards |= dispatches || direct;
            }
            require_id(forwards || imported,
                "asr.verify.trait_witness.polymorphic_dispatch",
                "A polymorphic witness adapter must forward its slot to the declared type's "
                "binding of the message or to the procedure its conformance binds");
        }
    }

    void verify_runtime_binding(const TraitImplementation_t &implementation,
            const trait_binding_t &binding) {
        verify_trait_binding(implementation.m_type_declaration, binding, true,
            implementation.m_implementing_type);
    }

    void verify_trait_binding(symbol_t *type_declaration,
            const trait_binding_t &binding, bool runtime, ttype_t *implementing_type = nullptr,
            ASRUtils::TraitAssociatedTypes *associated = nullptr) {
        ASRUtils::TraitAssociatedTypes unbound;
        if (!associated) associated = &unbound;
        const Location &loc = binding.loc;
        auto *required = verify_runtime_trait_procedure(binding.m_member, loc,
            "asr.verify.trait_binding.member_is_function");
        auto *procedure = verify_runtime_trait_procedure(binding.m_procedure, loc,
            "asr.verify.trait_binding.procedure_is_function");
        auto *required_signature = ASRUtils::get_FunctionType(required);
        auto *actual_signature = ASRUtils::get_FunctionType(procedure);
        require_with_loc_id(!runtime || (
                (required_signature->m_abi == abiType::Source ||
                    required_signature->m_abi == abiType::ExternalUndefined) &&
                (actual_signature->m_abi == abiType::Source ||
                    actual_signature->m_abi == abiType::ExternalUndefined)),
            "asr.verify.trait_witness.binding_abi",
            "A runtime witness binding requires the ordinary source calling convention", loc);
        require_with_loc_id(
                (!required_signature->m_pure || actual_signature->m_pure) &&
                (required_signature->m_elemental == actual_signature->m_elemental),
            "asr.verify.trait_witness.procedure_attributes",
            "A witness binding must preserve required pure and match elemental attributes", loc);
        // Hidden character lengths follow the explicit arguments; an
        // associated type bound to a character type gives the binding one
        // that its message does not have. The message's explicit receiver
        // corresponds to the binding's passed-object argument.
        size_t required_receiver = ASRUtils::trait_message_receiver(*required);
        bool explicit_receiver = required_receiver < required->n_args;
        std::vector<size_t> required_args = ASRUtils::trait_compared_arguments(*required);
        size_t n_procedure = explicit_argument_count(*procedure);
        size_t n_required = explicit_argument_count(*required) - (explicit_receiver ? 1 : 0);
        size_t ordinary = n_required + (binding.m_is_nopass ? 0 : 1);
        require_with_loc_id(explicit_receiver != binding.m_is_nopass,
            "asr.verify.trait_witness.receiver_binding",
            "A message with a receiver is implemented by a passed-object binding, and one "
            "without a receiver by a binding without a passed object", loc);
        // subroutine_from_function makes an aggregate result of a static
        // binding's procedure its last explicit argument, while the message
        // keeps its result, of type `itself` or an associated type. A
        // runtime binding's procedure has such a result only of a character,
        // an array, an allocatable or a derived type, which its slot passes
        // the same way.
        ASR::expr_t *lowered_result = required->m_return_var &&
            !procedure->m_return_var && n_procedure == ordinary + 1 &&
            (!runtime || lowered_trait_result(typed_expr_type(required->m_return_var)))
            ? procedure->m_args[--n_procedure] : nullptr;
        ASR::expr_t *result = lowered_result ? lowered_result : procedure->m_return_var;
        size_t receiver = n_procedure;
        if (!binding.m_is_nopass) {
            for (size_t i = 0; i < n_procedure; i++) {
                auto *arg = ASRUtils::EXPR2VAR(procedure->m_args[i]);
                if (binding.m_self_argument &&
                        std::string(arg->m_name) == binding.m_self_argument) receiver = i;
            }
            require_with_loc_id(receiver < n_procedure,
                "asr.verify.trait_witness.receiver",
                "A passed-object witness requires its declared receiver", loc);
            auto *self = ASRUtils::EXPR2VAR(procedure->m_args[receiver]);
            auto *req_self = explicit_receiver
                ? ASRUtils::EXPR2VAR(required->m_args[required_receiver]) : nullptr;
            require_with_loc_id(!explicit_receiver || (
                    receiver == required_receiver &&
                    std::string(self->m_name) == std::string(req_self->m_name) &&
                    self->m_intent == req_self->m_intent &&
                    self->m_target_attr == req_self->m_target_attr &&
                    self->m_presence == req_self->m_presence &&
                    self->m_value_attr == req_self->m_value_attr &&
                    self->m_is_volatile == req_self->m_is_volatile &&
                    self->m_is_asynchronous == req_self->m_is_asynchronous &&
                    self->m_contiguous_attr == req_self->m_contiguous_attr &&
                    self->n_codims == req_self->n_codims),
                "asr.verify.trait_witness.receiver_attributes",
                "A witness receiver must match its message receiver in position, name, intent, and attributes", loc);
            require_with_loc_id(
                    ASRUtils::trait_receiver_type_matches(*self, type_declaration, implementing_type) ||
                        (!type_declaration && !self->m_type_declaration &&
                            check_string_length_arguments &&
                            length_wildcard_dummy_type(*procedure, self->m_type, implementing_type)),
                "asr.verify.trait_witness.receiver_type",
                "A witness receiver must have its nominal implementing type, or a polymorphic "
                "ancestor, with polymorphism matching extensibility", loc);
        }
        require_with_loc_id(n_procedure == ordinary,
            "asr.verify.trait_witness.binding_signature",
            "A witness binding must have the message's ordinary arguments", loc);
        std::map<symbol_t*, symbol_t*> parameters;
        auto generic_mismatch = ASRUtils::trait_generic_correspondence(
            *required, *procedure, parameters);
        require_with_loc_id(generic_mismatch.empty(),
            "asr.verify.trait_binding.generic_contract",
            "A generic binding must preserve its universal contract: " + generic_mismatch, loc);
        if (n_procedure != ordinary) return;
        auto required_lengths = hidden_string_lengths(*required);
        auto procedure_lengths = hidden_string_lengths(*procedure);
        for (size_t i = 0, j = 0; i < n_procedure; i++) {
            if (i == receiver) continue;
            parameters.emplace(
                &ASRUtils::EXPR2VAR(required->m_args[required_args[j]])->base,
                &ASRUtils::EXPR2VAR(procedure->m_args[i])->base);
            // An assumed length is the corresponding hidden length.
            auto a = required_lengths.find(required_args[j]), b = procedure_lengths.find(i);
            if (a != required_lengths.end() && b != procedure_lengths.end()) {
                parameters.emplace(a->second, b->second);
            }
            j++;
        }
        for (size_t i = 0, j = 0; i < n_procedure; i++) {
            if (i == receiver) continue;
            auto *required_arg = required->m_args[required_args[j]];
            auto *actual = ASRUtils::EXPR2VAR(procedure->m_args[i]);
            auto *formal = ASRUtils::EXPR2VAR(required_arg);
            require_with_loc_id(!ASRUtils::trait_associated_type(required_arg) ||
                    !ASRUtils::trait_method_binder_type(*procedure, procedure->m_args[i]),
                "asr.verify.trait_witness.associated_type",
                "An associated type must be one type for each conformance, not a type "
                "parameter of its binding's generic procedure", loc);
            auto lowered_wildcard = [&](ASR::ttype_t *actual_base) {
                return !type_declaration && check_string_length_arguments &&
                    length_wildcard_dummy_type(*procedure, actual_base, implementing_type);
            };
            require_with_loc_id(ASRUtils::trait_implemented_types_equal(
                        required_arg, procedure->m_args[i], type_declaration,
                        implementing_type, parameters, associated, lowered_wildcard) &&
                    std::string(actual->m_name) == std::string(formal->m_name) &&
                    actual->m_intent == formal->m_intent &&
                    actual->m_presence == formal->m_presence &&
                    actual->m_value_attr == formal->m_value_attr &&
                    actual->m_target_attr == formal->m_target_attr &&
                    actual->m_contiguous_attr == formal->m_contiguous_attr &&
                    actual->m_is_volatile == formal->m_is_volatile &&
                    actual->m_is_asynchronous == formal->m_is_asynchronous &&
                    actual->n_codims == formal->n_codims,
                "asr.verify.trait_witness.binding_signature",
                "A witness binding must preserve ordinary argument names, types, and association attributes", loc);
            j++;
        }
        require_with_loc_id(!required->m_return_var || !result ||
                !ASRUtils::trait_associated_type(required->m_return_var) ||
                !ASRUtils::trait_method_binder_type(*procedure, result),
            "asr.verify.trait_witness.associated_type",
            "An associated type must be one type for each conformance, not a type "
            "parameter of its binding's generic procedure", loc);
        bool result_attrs_ok = true;
        if (!lowered_result && required->m_return_var && procedure->m_return_var) {
            auto *req_res = ASRUtils::expr_to_variable_or_null(required->m_return_var);
            auto *act_res = ASRUtils::expr_to_variable_or_null(procedure->m_return_var);
            if (req_res && act_res) {
                result_attrs_ok = req_res->m_contiguous_attr == act_res->m_contiguous_attr &&
                    req_res->m_target_attr == act_res->m_target_attr;
            }
        }
        require_with_loc_id(bool(required->m_return_var) == bool(result) &&
                result_attrs_ok &&
                (!lowered_result || ASRUtils::EXPR2VAR(lowered_result)->m_intent ==
                    intentType::Out || ASRUtils::EXPR2VAR(lowered_result)->m_intent ==
                    intentType::InOut) &&
                (!required->m_return_var || ASRUtils::trait_implemented_types_equal(
                    required->m_return_var, result, type_declaration,
                    implementing_type, parameters, associated)),
            "asr.verify.trait_witness.binding_signature",
            "A witness binding must preserve its message's result", loc);
    }

    TraitWitness_t *verify_trait_witness_reference(symbol_t *reference, const Location &loc) {
        require_with_loc_id(reference && symtab_in_scope(current_symtab, reference),
            "asr.verify.trait_borrow.witness_in_scope",
            "A borrowed view must reference visible selected evidence", loc);
        auto *symbol = ASRUtils::symbol_get_past_external(reference);
        require_with_loc_id(symbol && ASR::is_a<TraitWitness_t>(*symbol),
            "asr.verify.trait_borrow.witness",
            "A borrowed view requires a selected runtime witness", loc);
        return ASR::down_cast<TraitWitness_t>(symbol);
    }

    void visit_TraitPack(const TraitPack_t &x) {
        require_id(x.m_payload && x.m_witness && x.m_type,
            "asr.verify.trait_pack.required_fields",
            "A borrowed pack requires payload, selected witness, and view type");
        visit_expr(*x.m_payload);
        visit_ttype(*x.m_type);
        if (!check_external) return;
        auto *witness = verify_trait_witness_reference(x.m_witness, x.base.base.loc);
        verify_runtime_trait_evidence(*witness, x.base.base.loc);
        auto *type = ASRUtils::expr_type(x.m_payload);
        auto *scalar = ASRUtils::extract_type(type);
        auto *declaration = ASRUtils::symbol_get_past_external(
            witness->m_lifecycle.m_type_declaration);
        if (ASRUtils::is_trait_array(x.m_type)) {
            // A trait array borrows a nonpolymorphic array descriptor in place
            // (TD-46): a variable, a component or a section of one without a
            // vector subscript, whose elements the witness implements.
            auto *designator = ASRUtils::get_past_array_physical_cast(x.m_payload);
            bool vector = false;
            if (ASR::is_a<ArraySection_t>(*designator)) {
                auto *section = ASR::down_cast<ArraySection_t>(designator);
                for (size_t i = 0; i < section->n_args; i++) {
                    auto &index = section->m_args[i];
                    vector |= index.m_right && !index.m_left && !index.m_step &&
                        ASRUtils::is_array(ASRUtils::expr_type(index.m_right));
                }
                designator = section->m_v;
            }
            require_id(ASRUtils::is_array(type) &&
                    ASRUtils::extract_physical_type(type) ==
                        ASR::array_physical_typeType::DescriptorArray &&
                    ASRUtils::extract_n_dims_from_ttype(type) ==
                        ASRUtils::extract_n_dims_from_ttype(x.m_type) &&
                    ASR::is_a<StructType_t>(*scalar) && !ASRUtils::is_class_type(scalar) &&
                    ASRUtils::trait_contracts_equal(
                        &ASRUtils::trait_runtime_contract(x.m_type)->base, witness->m_contract) &&
                    !witness->m_lifecycle.m_polymorphic && !vector &&
                    (ASR::is_a<Var_t>(*designator) ||
                     ASR::is_a<StructInstanceMember_t>(*designator)) &&
                    ASRUtils::symbol_get_past_external(
                        ASRUtils::get_struct_sym_from_struct_expr(x.m_payload)) == declaration,
                "asr.verify.trait_pack.array",
                "A borrowed trait array requires a nonpolymorphic derived-type array "
                "descriptor of the same rank, designated without a vector subscript, "
                "whose type the witness implements");
            return;
        }
        // A class object is borrowed with its dynamic type by a polymorphic
        // witness of its declared type, or exactly when that type is sealed.
        bool polymorphic = ASR::is_a<StructType_t>(*scalar) && ASRUtils::is_class_type(scalar);
        require_id(ASR::is_a<TraitObjectType_t>(*x.m_type) &&
                ASRUtils::trait_contracts_equal(
                    &ASRUtils::trait_runtime_contract(x.m_type)->base, witness->m_contract) &&
                ASR::is_a<StructType_t>(*scalar) && !ASRUtils::is_array(type) &&
                (!polymorphic || witness->m_lifecycle.m_polymorphic ||
                    ASR::down_cast<Struct_t>(declaration)->m_is_sealed),
            "asr.verify.trait_pack.exact_scalar",
            "A borrowed pack requires exact, nonpolymorphic concrete storage and its contract");
        require_id(polymorphic || !witness->m_lifecycle.m_polymorphic,
            "asr.verify.trait_pack.polymorphic",
            "A polymorphic witness borrows only a class object of its declared type");
        require_id(!polymorphic || (!ASRUtils::is_unlimited_polymorphic_type(scalar) &&
                (ASR::is_a<Var_t>(*x.m_payload) ||
                 ASR::is_a<StructInstanceMember_t>(*x.m_payload) ||
                 ASR::is_a<ArrayItem_t>(*x.m_payload))),
            "asr.verify.trait_pack.polymorphic",
            "A polymorphic pack must borrow an existing class object designator");
        // A value of its statement is materialized by the passes before code
        // generation; a structure constant is static data that they leave in
        // place, so it is not one. A designator that stands for a compile-time
        // value (ASRUtils::is_constant_designator) is not storage either: it is
        // lowered to its value, which leaves a pack of it no address to borrow.
        bool statement_value = ASR::is_a<StructConstructor_t>(*x.m_payload) ||
            (ASR::is_a<FunctionCall_t>(*x.m_payload) &&
             !ASRUtils::is_allocatable(type) && !ASRUtils::is_pointer(type));
        require_id(statement_value || ASR::is_a<Var_t>(*x.m_payload) ||
                ASR::is_a<StructInstanceMember_t>(*x.m_payload) ||
                ASR::is_a<ArrayItem_t>(*x.m_payload),
            "asr.verify.trait_pack.borrowed_designator",
            "A borrowed pack must preserve an existing payload designator or a value of its statement");
        require_id(statement_value || !ASRUtils::is_constant_designator(x.m_payload),
            "asr.verify.trait_pack.constant_designator",
            "A borrowed pack cannot designate a named constant or a value folded from one as storage");
        require_id(ASRUtils::symbol_get_past_external(
                    ASRUtils::get_struct_sym_from_struct_expr(x.m_payload)) == declaration,
            "asr.verify.trait_pack.nominal_type",
            "A borrowed payload's nominal type must match its selected witness");
    }

    void visit_TraitDeferredPack(const TraitDeferredPack_t &x) {
        if (x.m_payload && x.m_constraint && typed_expr_type(x.m_payload) &&
                ASR::is_a<StructType_t>(*typed_expr_type(x.m_payload))) {
            // A value of a symbolic generic type instance, packed by a
            // conformance of its definition.
            ASR::symbol_t *declaration = ASRUtils::get_struct_sym_from_struct_expr(x.m_payload);
            declaration = declaration ? ASRUtils::symbol_get_past_external(declaration) : nullptr;
            auto *instance = declaration && ASR::is_a<Struct_t>(*declaration) &&
                    ASRUtils::is_symbolic_generic_instance(*ASR::down_cast<Struct_t>(declaration))
                ? ASR::down_cast<Struct_t>(declaration) : nullptr;
            require_id(instance && x.m_type && ASR::is_a<TraitObjectType_t>(*x.m_type) &&
                    symtab_in_scope(current_symtab, x.m_constraint),
                "asr.verify.trait_deferred_pack.fields",
                "A deferred pack of a derived value requires a symbolic generic type "
                "instance and visible conformance");
            visit_expr(*x.m_payload);
            visit_ttype(*x.m_type);
            if (!check_external || !instance) return;
            ASR::symbol_t *conformance = ASRUtils::symbol_get_past_external(x.m_constraint);
            require_id(conformance && ASR::is_a<TraitImplementation_t>(*conformance) &&
                    ASRUtils::symbol_get_past_external(
                        ASR::down_cast<TraitImplementation_t>(conformance)->m_type_declaration) ==
                        &ASRUtils::generic_instance_definition(
                            *ASRUtils::generic_type_instance(*instance))->base,
                "asr.verify.trait_deferred_pack.constraint",
                "A deferred pack of a symbolic generic type instance requires a "
                "conformance of its definition");
            return;
        }
        require_id(x.m_payload && x.m_constraint && x.m_type &&
                typed_expr_type(x.m_payload) &&
                ASR::is_a<TypeParameter_t>(*typed_expr_type(x.m_payload)) &&
                ASR::is_a<TraitObjectType_t>(*x.m_type) &&
                symtab_in_scope(current_symtab, x.m_constraint),
            "asr.verify.trait_deferred_pack.fields",
            "A deferred pack requires a scalar type parameter, visible constraint and borrowed contract");
        visit_expr(*x.m_payload);
        visit_ttype(*x.m_type);
        if (!check_external) return;
        auto *symbol = ASRUtils::symbol_get_past_external(x.m_constraint);
        require_id(symbol && ASR::is_a<TraitConstraint_t>(*symbol),
            "asr.verify.trait_deferred_pack.constraint",
            "Deferred packing must retain a checked nominal constraint");
        auto *constraint = ASR::down_cast<TraitConstraint_t>(symbol);
        auto *parameter = ASRUtils::trait_type_parameter(x.m_payload);
        require_id(parameter &&
                parameter == ASRUtils::symbol_get_past_external(constraint->m_parameter),
            "asr.verify.trait_deferred_pack.parameter",
            "Deferred evidence must belong to the payload's scoped generic binder");
        bool in_generic = false;
        for (auto *scope = current_symtab; scope; scope = scope->parent) {
            if (scope == constraint->m_parent_symtab) in_generic = true;
        }
        require_id(in_generic,
            "asr.verify.trait_deferred_pack.scope",
            "A deferred pack may exist only within its checked generic definition");
        if (auto *binder = ASRUtils::conformance_constraint_binder(*constraint)) {
            // A value of type(U) packed as class(P) by `P :: U`.
            require_id(ASRUtils::trait_object_binder(x.m_type) == binder,
                "asr.verify.trait_deferred_pack.implication",
                "The binder's declared constraints must guarantee the requested runtime operations");
            return;
        }
        auto *trait = ASRUtils::symbol_get_past_external(constraint->m_trait);
        require_id(trait && ASR::is_a<Trait_t>(*trait) &&
                ASR::down_cast<Trait_t>(trait)->m_kind == trait_kindType::UniversalTrait,
            "asr.verify.trait_deferred_pack.nominal",
            "A deferred runtime argument requires an open nominal domain, not a finite type set");
        auto hierarchy = verify_trait_hierarchy(*ASR::down_cast<Trait_t>(trait), x.base.base.loc);
        auto *target = ASRUtils::symbol_get_past_external(
            ASRUtils::trait_runtime_contract(x.m_type)->m_trait);
        bool provided = false;
        for (auto *origin : hierarchy.traits) provided |= &origin->base == target;
        require_id(provided,
            "asr.verify.trait_deferred_pack.implication",
            "The binder's declared constraints must guarantee the requested runtime operations");
    }

    ttype_t *verify_trait_owner(expr_t *owner, const Location &loc,
            bool defining = true) {
        auto *type = typed_expr_type(owner);
        if (!check_external && !type) {
            if (owner) visit_expr(*owner);
            return nullptr;
        }
        require_with_loc_id(owner && (ASR::is_a<Var_t>(*owner) ||
                ASR::is_a<StructInstanceMember_t>(*owner) ||
                (!defining && (ASR::is_a<FunctionCall_t>(*owner) ||
                    ASR::is_a<TraitFunctionCall_t>(*owner)))) &&
                ASRUtils::is_trait_owner(type),
            "asr.verify.trait_owner.storage",
            "An owning operation requires a scalar allocatable trait slot or a borrowed function result", loc);
        if (ASR::is_a<FunctionCall_t>(*owner) || ASR::is_a<TraitFunctionCall_t>(*owner)) {
            visit_expr(*owner);
            return ASRUtils::extract_type(type);
        }
        if (!check_external) {
            visit_expr(*owner);
            return ASRUtils::extract_type(type);
        }
        auto *variable = ASRUtils::trait_owner_variable(owner);
        require_with_loc_id(variable != nullptr,
            "asr.verify.trait_owner.storage",
            "An owning operation must designate a declared allocatable variable", loc);
        require_with_loc_id(!defining || ASRUtils::trait_owner_is_definable(owner),
            "asr.verify.trait_owner.definable",
            "An owning operation cannot define an intent(in) allocation slot", loc);
        visit_expr(*owner);
        auto *saved_scope = current_symtab;
        current_symtab = variable->m_parent_symtab;
        visit_ttype(*variable->m_type);
        current_symtab = saved_scope;
        return ASRUtils::extract_type(type);
    }

    void verify_trait_copy_source(expr_t *source, ttype_t *target,
            symbol_t *selected_witness, const Location &loc) {
        auto *type = typed_expr_type(source);
        if (!check_external && !type) {
            if (source) visit_expr(*source);
            return;
        }
        if (selected_witness) {
            require_with_loc_id(type && ASR::is_a<StructType_t>(*ASRUtils::extract_type(type)) &&
                    !ASRUtils::is_array(type) && !ASRUtils::is_class_type(ASRUtils::extract_type(type)),
                "asr.verify.trait_owner.exact_scalar",
                "A concrete owning source must be an exact nonpolymorphic scalar value", loc);
            visit_expr(*source);
            if (!check_external) return;
            auto *witness = verify_trait_witness_reference(selected_witness, loc);
            auto *implementation = verify_runtime_trait_evidence(*witness, loc);
            require_with_loc_id(!witness->m_lifecycle.m_polymorphic,
                "asr.verify.trait_owner.exact_scalar",
                "A concrete owning source requires the witness of its exact type", loc);
            require_with_loc_id(!ASR::down_cast<Struct_t>(
                    ASRUtils::symbol_get_past_external(
                        witness->m_lifecycle.m_type_declaration))->m_is_abstract,
                "asr.verify.trait_owner.concrete_type",
                "An owning copy cannot instantiate an abstract concrete type", loc);
            require_with_loc_id(ASRUtils::symbol_get_past_external(
                        ASRUtils::get_struct_sym_from_struct_expr(source)) ==
                    ASRUtils::symbol_get_past_external(implementation->m_type_declaration) &&
                    ASRUtils::trait_contracts_equal(witness->m_contract,
                        &ASRUtils::trait_runtime_contract(target)->base),
                "asr.verify.trait_owner.nominal_type",
                "An owning value must match its selected nominal witness and target contract", loc);
            return;
        }
        require_with_loc_id(type && ASR::is_a<TraitObjectType_t>(*type),
            "asr.verify.trait_owner.source",
            "An owning copy must explicitly borrow its source, not copy an ownership slot", loc);
        visit_expr(*source);
        visit_ttype(*type);
        if (!check_external) return;
        require_with_loc_id(ASRUtils::trait_contracts_equal(type, target),
            "asr.verify.trait_owner.contract",
            "An owning copy must retain the source's declared contract and selected witness", loc);
    }

    void visit_TraitBorrow(const TraitBorrow_t &x) {
        auto *source_type = typed_expr_type(x.m_owner);
        auto *owner_type = ASRUtils::is_trait_pointer(source_type)
            ? verify_trait_pointer(x.m_owner, x.base.base.loc, false)
            : verify_trait_owner(x.m_owner, x.base.base.loc, false);
        require_id(x.m_type && ASR::is_a<TraitObjectType_t>(*x.m_type),
            "asr.verify.trait_borrow.type", "Borrowing cannot transfer ownership");
        visit_ttype(*x.m_type);
        if (!check_external) return;
        require_id(ASRUtils::trait_contracts_equal(owner_type, x.m_type),
            "asr.verify.trait_borrow.contract",
            "Borrowing an owner must preserve its declared contract");
    }

    void visit_TraitInspect(const TraitInspect_t &x) {
        auto *view_type = typed_expr_type(x.m_view);
        if (!check_external && !view_type) {
            if (x.m_view) visit_expr(*x.m_view);
            if (x.m_type) visit_ttype(*x.m_type);
            return;
        }
        require_id(view_type && ASR::is_a<TraitObjectType_t>(*view_type) &&
                x.m_type && ASR::is_a<StructType_t>(*x.m_type) &&
                ASRUtils::is_unlimited_polymorphic_type(x.m_type) &&
                !ASR::down_cast<StructType_t>(x.m_type)->m_is_cstruct,
            "asr.verify.trait_inspect.view",
            "Concrete inspection requires a borrowed scalar trait and an ordinary class(*) view");
        visit_expr(*x.m_view);
        visit_ttype(*x.m_type);
        require_id(x.m_type_declaration && symtab_in_scope(current_symtab, x.m_type_declaration),
            "asr.verify.trait_inspect.declaration",
            "The ordinary inspection view must carry an in-scope type declaration");
        if (!check_external) return;
        auto *declaration = ASRUtils::symbol_get_past_external(x.m_type_declaration);
        require_id(declaration && ASR::is_a<Struct_t>(*declaration) &&
                ASRUtils::is_unlimited_polymorphic_type(declaration),
            "asr.verify.trait_inspect.declaration",
            "Concrete inspection cannot claim an unchecked concrete type");
    }

    // The operands of a runtime conformance query (TD-11).
    template <typename T>
    void verify_conformance_query(const T &x) {
        auto *selector = typed_expr_type(x.m_selector);
        if (!check_external && !selector) {
            if (x.m_selector) visit_expr(*x.m_selector);
            if (x.m_type) visit_ttype(*x.m_type);
            return;
        }
        require_id(selector && !ASRUtils::is_array(selector) &&
                ASRUtils::is_class_type(ASRUtils::extract_type(selector)),
            "asr.verify.trait_conformance.selector",
            "A conformance query inspects a scalar ordinary polymorphic selector");
        visit_expr(*x.m_selector);
        visit_ttype(*x.m_type);
        require_id(x.m_contract && symtab_in_scope(current_symtab, x.m_contract),
            "asr.verify.trait_conformance.contract",
            "A conformance query names an in-scope runtime contract");
        for (size_t i = 0; i < x.n_witnesses; i++) {
            require_id(x.m_witnesses[i] && symtab_in_scope(current_symtab, x.m_witnesses[i]),
                "asr.verify.trait_conformance.witness",
                "A conformance query names in-scope retroactive witnesses");
        }
        if (!check_external) return;
        auto *contract = ASRUtils::symbol_get_past_external(x.m_contract);
        if (ASRUtils::trait_parameter_binder(contract)) {
            // `class is (P)` of a trait parameter, resolved by instantiation.
            require_id(_inside_template && x.n_witnesses == 0,
                "asr.verify.trait_conformance.trait_parameter",
                "A conformance query of a trait parameter may exist only within its "
                "generic, without witnesses");
            return;
        }
        if (ASRUtils::trait_descriptor_variable(contract)) {
            // `class is (P)` in an erased entry queries the trait of the
            // descriptor its caller passes, in the conformance tables only.
            require_id(x.n_witnesses == 0,
                "asr.verify.trait_conformance.descriptor",
                "A conformance query of an erased trait parameter has no witnesses");
            return;
        }
        require_id(contract && ASR::is_a<TraitRuntimeContract_t>(*contract) &&
                !ASR::down_cast<TraitRuntimeContract_t>(contract)->m_anonymous,
            "asr.verify.trait_conformance.contract",
            "A conformance query asks for one named trait");
        std::set<ASR::symbol_t*> types;
        for (size_t i = 0; i < x.n_witnesses; i++) {
            auto *symbol = ASRUtils::symbol_get_past_external(x.m_witnesses[i]);
            auto *witness = symbol && ASR::is_a<TraitWitness_t>(*symbol)
                ? ASR::down_cast<TraitWitness_t>(symbol) : nullptr;
            auto *implementation = witness
                ? ASRUtils::symbol_get_past_external(witness->m_implementation) : nullptr;
            require_id(witness && ASRUtils::symbol_get_past_external(witness->m_contract) ==
                    contract && implementation &&
                    ASR::is_a<TraitImplementation_t>(*implementation) &&
                    !ASRUtils::trait_conformance_in_table(
                        *ASR::down_cast<TraitImplementation_t>(implementation)) &&
                    types.insert(ASRUtils::symbol_get_past_external(
                        witness->m_lifecycle.m_type_declaration)).second,
                "asr.verify.trait_conformance.witness",
                "A conformance query searches one retroactive conformance of each type "
                "to its trait; the others are in the runtime conformance tables");
        }
    }

    void visit_TraitConforms(const TraitConforms_t &x) {
        require_id(x.m_type && ASR::is_a<Logical_t>(*x.m_type),
            "asr.verify.trait_conformance.type",
            "A conformance query is logical");
        verify_conformance_query(x);
    }

    void visit_TraitDiscover(const TraitDiscover_t &x) {
        require_id(x.m_type && ASR::is_a<TraitObjectType_t>(*x.m_type) &&
                ASRUtils::symbol_get_past_external(
                    ASR::down_cast<TraitObjectType_t>(x.m_type)->m_contract) ==
                ASRUtils::symbol_get_past_external(x.m_contract),
            "asr.verify.trait_conformance.type",
            "A discovered conformance is a borrowed view of the queried trait");
        verify_conformance_query(x);
    }

    void visit_TraitProject(const TraitProject_t &x) {
        auto *source = typed_expr_type(x.m_view);
        if (!check_external && !source) {
            if (x.m_view) visit_expr(*x.m_view);
            if (x.m_type) visit_ttype(*x.m_type);
            return;
        }
        require_id(source && x.m_type &&
                ((ASR::is_a<TraitObjectType_t>(*source) &&
                  ASR::is_a<TraitObjectType_t>(*x.m_type)) ||
                 (ASRUtils::is_trait_pointer(source) &&
                  ASRUtils::is_trait_pointer(x.m_type))),
            "asr.verify.trait_project.view_kind",
            "A projection preserves borrowed or nonowning pointer storage");
        visit_expr(*x.m_view);
        visit_ttype(*x.m_type);
        if (!check_external) return;
        auto *source_contract = ASRUtils::symbol_get_past_external(
            ASR::down_cast<TraitObjectType_t>(ASRUtils::extract_type(source))->m_contract);
        auto *target_contract = ASRUtils::symbol_get_past_external(
            ASR::down_cast<TraitObjectType_t>(ASRUtils::extract_type(x.m_type))->m_contract);
        require_id(source_contract && target_contract &&
                ASR::is_a<TraitRuntimeContract_t>(*source_contract) &&
                ASR::is_a<TraitRuntimeContract_t>(*target_contract),
            "asr.verify.trait_project.contract",
            "A projection requires resolved source and result contracts");
        auto *from = ASR::down_cast<TraitRuntimeContract_t>(source_contract);
        auto *to = ASR::down_cast<TraitRuntimeContract_t>(target_contract);
        auto *source_trait = ASRUtils::symbol_get_past_external(from->m_trait);
        auto *target_trait = ASRUtils::symbol_get_past_external(to->m_trait);
        require_id(source_trait && target_trait && ASR::is_a<Trait_t>(*source_trait) &&
                ASR::is_a<Trait_t>(*target_trait),
            "asr.verify.trait_project.contract", "Projection contracts require resolved traits");
        verify_trait_hierarchy(*ASR::down_cast<Trait_t>(source_trait), x.base.base.loc);
        verify_trait_hierarchy(*ASR::down_cast<Trait_t>(target_trait), x.base.base.loc);
        require_id(ASRUtils::trait_contract_implies(*from, *to),
            "asr.verify.trait_project.parent",
            "A projection may select only guaranteed original nominal requirements");
        std::vector<int64_t> expected;
        require_id(ASRUtils::trait_projection_slots(*from, *to, expected) &&
                x.n_slots == expected.size() && (!x.n_slots || x.m_slots),
            "asr.verify.trait_project.slots",
            "A projection must explicitly map every target callable from the source view");
        for (size_t i = 0; i < x.n_slots; i++) {
            require_id(x.m_slots[i].m_source == expected[i],
                "asr.verify.trait_project.slot_origin",
                "A projection slot must preserve every target origin and its selected implementation");
            auto *source_procedure = verify_runtime_trait_slot(*from, x.m_slots[i].m_source, x.base.base.loc);
            auto *target_procedure = verify_runtime_trait_slot(*to, i, x.base.base.loc);
            auto mismatch = ASRUtils::trait_method_mismatch(*source_procedure, *target_procedure, 1, 1);
            require_id(mismatch.difference == ASRUtils::TraitMethodDifference::None &&
                    ASRUtils::EXPR2VAR(source_procedure->m_args[0])->m_intent ==
                        ASRUtils::EXPR2VAR(target_procedure->m_args[0])->m_intent,
                "asr.verify.trait_project.signature", "Projection must preserve the ordinary callable signature");
        }
    }

    ttype_t *verify_trait_pointer(expr_t *pointer, const Location &loc,
            bool defining) {
        auto *type = typed_expr_type(pointer);
        if (!check_external && !type) {
            if (pointer) visit_expr(*pointer);
            return nullptr;
        }
        require_with_loc_id(pointer &&
                (ASR::is_a<Var_t>(*pointer) || ASR::is_a<StructInstanceMember_t>(*pointer)) &&
                ASRUtils::is_trait_pointer(type),
            "asr.verify.trait_pointer.storage",
            "A trait pointer operation requires a scalar pointer variable", loc);
        if (ASR::is_a<Var_t>(*pointer)) {
            if (check_external) {
                auto *variable = ASRUtils::get_variable_from_symbol(
                    ASR::down_cast<Var_t>(pointer)->m_v);
                require_with_loc_id(variable &&
                        (!defining || variable->m_intent != intentType::In),
                    "asr.verify.trait_pointer.definable",
                    "An intent(in) trait pointer cannot change association", loc);
            }
        } else if (defining && check_external) {
            require_with_loc_id(ASRUtils::association_is_definable(pointer),
                "asr.verify.trait_pointer.definable",
                "An intent(in) trait pointer cannot change association", loc);
        }
        visit_expr(*pointer);
        return ASRUtils::extract_type(type);
    }

    void verify_trait_pointer_value(expr_t *value, ttype_t *target,
            const Location &loc) {
        auto *type = typed_expr_type(value);
        if (!check_external && !type) {
            if (value) visit_expr(*value);
            return;
        }
        require_with_loc_id(type &&
                (ASR::is_a<TraitObjectType_t>(*type) ||
                 ASRUtils::is_trait_pointer(type)) &&
                (!check_external || ASRUtils::is_valid_pointer_assignment_target(value)),
            "asr.verify.trait_pointer.target",
            "A persistent trait view requires an existing target or pointer", loc);
        visit_expr(*value);
        if (!check_external) return;
        require_with_loc_id(ASRUtils::trait_contracts_equal(type, target),
            "asr.verify.trait_pointer.contract",
            "Pointer association must preserve the declared trait contract", loc);
    }

    void visit_TraitAssociate(const TraitAssociate_t &x) {
        auto *type = verify_trait_pointer(x.m_target, x.base.base.loc, true);
        if (x.m_value) verify_trait_pointer_value(x.m_value, type, x.base.base.loc);
    }

    void visit_PointerAssociated(const PointerAssociated_t &x) {
        require_id(!x.m_ptr || !ASR::is_a<Var_t>(*x.m_ptr) ||
                !ASRUtils::association_variable(x.m_ptr),
            "asr.verify.association.pointer_attribute",
            "A construct association is not a pointer inquiry's POINTER argument");
        require_id(!check_external || !ASRUtils::association_variable(x.m_tgt) ||
                ASRUtils::is_valid_pointer_assignment_target(x.m_tgt),
            "asr.verify.association.target",
            "An association used as a pointer target must retain TARGET");
        if (ASRUtils::is_trait_pointer(typed_expr_type(x.m_ptr)) &&
                !ASR::is_a<PointerNullConstant_t>(*x.m_ptr)) {
            auto *type = verify_trait_pointer(x.m_ptr, x.base.base.loc, false);
            if (x.m_tgt) verify_trait_pointer_value(x.m_tgt, type, x.base.base.loc);
        }
        BaseWalkVisitor::visit_PointerAssociated(x);
    }

    void visit_TraitAllocate(const TraitAllocate_t &x) {
        auto *target_type = typed_expr_type(x.m_target);
        auto *type = ASRUtils::is_trait_pointer(target_type)
            ? verify_trait_pointer(x.m_target, x.base.base.loc, true)
            : verify_trait_owner(x.m_target, x.base.base.loc);
        require_id((x.m_source || x.m_witness) &&
                (!x.m_copy_value || x.m_source) &&
                (bool(x.m_type_declaration) == !bool(x.m_source)),
            "asr.verify.trait_allocate.initialization",
            "Allocation requires a source or typed witness, and only SOURCE copies a value");
        if (x.m_source) {
            verify_trait_copy_source(x.m_source, type, x.m_witness, x.base.base.loc);
        } else if (check_external) {
            auto *witness = verify_trait_witness_reference(x.m_witness, x.base.base.loc);
            verify_runtime_trait_evidence(*witness, x.base.base.loc);
            require_id(!witness->m_lifecycle.m_polymorphic,
                "asr.verify.trait_allocate.nominal_type",
                "Typed allocation requires the witness of its exact type");
            require_id(symtab_in_scope(current_symtab, x.m_type_declaration) &&
                    ASRUtils::symbol_get_past_external(x.m_type_declaration) ==
                    ASRUtils::symbol_get_past_external(witness->m_lifecycle.m_type_declaration),
                "asr.verify.trait_allocate.nominal_type",
                "Typed allocation must preserve its explicitly selected nominal type");
            require_id(!ASR::down_cast<Struct_t>(ASRUtils::symbol_get_past_external(
                    witness->m_lifecycle.m_type_declaration))->m_is_abstract,
                "asr.verify.trait_owner.concrete_type",
                "Typed allocation requires an instantiable concrete type");
            require_id(ASRUtils::trait_contracts_equal(witness->m_contract,
                    &ASRUtils::trait_runtime_contract(type)->base),
                "asr.verify.trait_allocate.contract",
                "Typed allocation requires a witness of the owner's exact contract");
        }
    }

    void visit_TraitArrayAllocate(const TraitArrayAllocate_t &x) {
        auto *type = typed_expr_type(x.m_target);
        if (!check_external && !type) {
            BaseWalkVisitor::visit_TraitArrayAllocate(x);
            return;
        }
        require_id(ASRUtils::is_trait_array_owner_designator(x.m_target) &&
                x.n_dims == (size_t)ASRUtils::extract_n_dims_from_ttype(type),
            "asr.verify.trait_array_allocate.target",
            "A runtime trait array allocation allocates every dimension of an owner variable");
        for (size_t i = 0; i < x.n_dims; i++) {
            require_id(x.m_dims[i].m_length != nullptr,
                "asr.verify.trait_array_allocate.target",
                "A runtime trait array allocation allocates every dimension of an owner variable");
        }
        if (!x.m_witness && !x.m_source) {
            // Element-wise allocation: elements start unallocated (C1).
        } else if (!x.m_witness) {
            // A view source carries the elements' dynamic type and witness.
            auto *source_type = typed_expr_type(x.m_source);
            require_id(source_type && ASR::is_a<TraitObjectType_t>(*source_type),
                "asr.verify.trait_array_allocate.source",
                "A runtime trait array allocation without a witness takes a scalar view source");
            require_id(!check_external || ASRUtils::trait_contracts_equal(source_type,
                    ASRUtils::type_get_past_array(ASRUtils::type_get_past_allocatable(type))),
                "asr.verify.trait_array_allocate.source",
                "The view source of a runtime trait array allocation has the owner's contract");
        } else if (check_external) {
            auto *witness = verify_trait_witness_reference(x.m_witness, x.base.base.loc);
            verify_runtime_trait_evidence(*witness, x.base.base.loc);
            auto *concrete = ASRUtils::symbol_get_past_external(
                witness->m_lifecycle.m_type_declaration);
            require_id(!witness->m_lifecycle.m_polymorphic &&
                    !ASR::down_cast<Struct_t>(concrete)->m_is_abstract,
                "asr.verify.trait_owner.concrete_type",
                "Typed allocation requires an instantiable concrete type");
            require_id(ASRUtils::trait_contracts_equal(witness->m_contract,
                    &ASRUtils::trait_runtime_contract(ASRUtils::type_get_past_array(
                        ASRUtils::type_get_past_allocatable(type)))->base),
                "asr.verify.trait_allocate.contract",
                "Typed allocation requires a witness of the owner's exact contract");
            require_id(!x.m_source || (!ASRUtils::is_array(typed_expr_type(x.m_source)) &&
                    ASR::is_a<StructType_t>(*typed_expr_type(x.m_source)) &&
                    !ASRUtils::is_class_type(typed_expr_type(x.m_source)) &&
                    ASRUtils::symbol_get_past_external(
                        ASRUtils::get_struct_sym_from_struct_expr(x.m_source)) == concrete),
                "asr.verify.trait_array_allocate.source",
                "The source of a runtime trait array allocation is a scalar of the witness's type");
        }
        BaseWalkVisitor::visit_TraitArrayAllocate(x);
    }

    void visit_TraitAssignment(const TraitAssignment_t &x) {
        if (!check_external && !typed_expr_type(x.m_target)) {
            if (x.m_target) visit_expr(*x.m_target);
            if (x.m_value) visit_expr(*x.m_value);
            return;
        }
        if (ASRUtils::is_trait_array_owning_designator(x.m_target)) {
            require_id(!check_external || ASRUtils::trait_owner_is_definable(x.m_target),
                "asr.verify.trait_owner.definable",
                "An owning operation cannot define an intent(in) allocation slot");
            visit_expr(*x.m_target);
            auto *target_type = typed_expr_type(x.m_target);
            auto *value_type = typed_expr_type(x.m_value);
            if (ASRUtils::is_array(value_type)) {
                require_id(x.m_witness == nullptr,
                    "asr.verify.trait_owner.source",
                    "Whole-array trait assignment takes a trait array without a scalar witness");
                require_id(ASRUtils::is_trait_array(ASRUtils::type_get_past_allocatable(value_type)) &&
                        ASRUtils::extract_n_dims_from_ttype(value_type) ==
                        ASRUtils::extract_n_dims_from_ttype(target_type),
                    "asr.verify.trait_owner.source",
                    "Whole-array trait assignment requires a trait array of the same rank");
                require_id(!check_external || ASRUtils::trait_contracts_equal(
                        ASRUtils::extract_type(value_type), ASRUtils::extract_type(target_type)),
                    "asr.verify.trait_owner.contract",
                    "Whole-array trait assignment requires the target's exact contract");
                visit_expr(*x.m_value);
                return;
            }
            verify_trait_copy_source(x.m_value, ASRUtils::extract_type(target_type),
                x.m_witness, x.base.base.loc);
            return;
        }
        if (ASRUtils::is_trait_array_element(x.m_target)) {
            // An element keeps the dynamic type that the elements share.
            require_id(!check_external || ASRUtils::association_is_definable(x.m_target),
                "asr.verify.trait_owner.definable",
                "An element of a nondefinable runtime trait array cannot be assigned");
            visit_expr(*x.m_target);
            verify_trait_copy_source(x.m_value, typed_expr_type(x.m_target), x.m_witness,
                x.base.base.loc);
            return;
        }
        auto *type = verify_trait_owner(x.m_target, x.base.base.loc);
        verify_trait_copy_source(x.m_value, type, x.m_witness, x.base.base.loc);
    }

    void reject_implicit_trait_type(ttype_t *type, const Location &loc) {
        require_with_loc_id(!type || !ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(type)),
            "asr.verify.trait_owner.explicit_protocol",
            "Trait storage requires checked allocation, copying and cleanup operations", loc);
    }

    void reject_implicit_trait_storage(expr_t *value, const Location &loc) {
        reject_implicit_trait_type(typed_expr_type(value), loc);
    }

    void visit_Nullify(const Nullify_t &x) {
        for (size_t i = 0; i < x.n_vars; i++) {
            auto *association = ASRUtils::association_variable(x.m_vars[i]);
            require_id(!association || (!ASR::is_a<Var_t>(*x.m_vars[i]) &&
                    association->m_intent != intentType::In),
                "asr.verify.association.pointer_attribute",
                "A construct association is not a pointer and cannot nullify a read-only subobject");
            if (ASRUtils::is_trait_pointer(typed_expr_type(x.m_vars[i]))) {
                verify_trait_pointer(x.m_vars[i], x.base.base.loc, true);
            } else {
                reject_implicit_trait_storage(x.m_vars[i], x.base.base.loc);
            }
        }
        BaseWalkVisitor::visit_Nullify(x);
    }

    void visit_TraitReceiver(const TraitReceiver_t &x) {
        require_id(x.m_view && x.m_witness && x.m_type_declaration && x.m_type,
            "asr.verify.trait_receiver.required_fields",
            "Concrete recovery requires a view, witness, and nominal type");
        visit_expr(*x.m_view);
        visit_ttype(*x.m_type);
        if (!check_external) return;
        auto *witness = verify_trait_witness_reference(x.m_witness, x.base.base.loc);
        verify_runtime_trait_evidence(*witness, x.base.base.loc);
        auto *view_type = typed_expr_type(x.m_view);
        require_id(view_type && ASR::is_a<TraitObjectType_t>(*view_type),
            "asr.verify.trait_receiver.nominal_type",
            "Concrete recovery requires a scalar trait view");
        visit_ttype(*view_type);
        require_id(ASRUtils::trait_contracts_equal(
                    &ASRUtils::trait_runtime_contract(view_type)->base, witness->m_contract) &&
                ASR::is_a<StructType_t>(*x.m_type) &&
                ASRUtils::is_class_type(x.m_type) == bool(witness->m_lifecycle.m_polymorphic) &&
                x.m_type_declaration && symtab_in_scope(current_symtab, x.m_type_declaration) &&
                ASRUtils::symbol_get_past_external(x.m_type_declaration) ==
                    ASRUtils::symbol_get_past_external(witness->m_lifecycle.m_type_declaration),
            "asr.verify.trait_receiver.nominal_type",
            "Concrete recovery must preserve the witness's proven nominal payload type");
        auto *scope = current_symtab;
        while (scope && scope->asr_owner && ASR::is_a<symbol_t>(*scope->asr_owner) &&
                !ASR::is_a<Function_t>(*ASR::down_cast<symbol_t>(scope->asr_owner))) {
            scope = scope->parent;
        }
        bool authorized = false;
        for (size_t i = 0; i < witness->n_procedures; i++) {
            auto *function = verify_runtime_trait_procedure(witness->m_procedures[i],
                x.base.base.loc, "asr.verify.trait_witness.unique_procedure");
            if (scope && scope->parent == witness->m_symtab &&
                    (ASR::asr_t*)function == scope->asr_owner) {
                authorized = function->n_args && same_variable(x.m_view, function->m_args[0]);
            }
        }
        require_id(authorized, "asr.verify.trait_receiver.authorized_adapter",
            "Only a selected witness's adapter may recover its own borrowed receiver");
    }

    template <typename T>
    void verify_trait_call(const T &x) {
        if (ASRUtils::is_trait_dictionary_call(x.m_args, x.n_args)) {
            visit_ttype(*typed_expr_type(x.m_args[0].m_value));
            if (!check_external) return;
            size_t n_slots = 0;
            auto *slots = ASRUtils::trait_call_slots(x.m_args[0].m_value, n_slots);
            require_id(slots && x.m_slot >= 0 && (size_t)x.m_slot < n_slots &&
                    ASRUtils::symbol_get_past_external(x.m_name) ==
                        ASRUtils::symbol_get_past_external(slots[x.m_slot].m_procedure),
                "asr.verify.trait_call.slot",
                "A dictionary call must name the interface at its dictionary's slot");
            return;
        }
        require_id(x.n_args > 0 && x.m_args && x.m_args[0].m_value &&
                typed_expr_type(x.m_args[0].m_value) &&
                ASR::is_a<TraitObjectType_t>(*typed_expr_type(x.m_args[0].m_value)),
            "asr.verify.trait_call.receiver",
            "A runtime trait call requires a borrowed view as its first argument");
        for (size_t i = 1; i < x.n_args; i++) {
            if (x.m_args[i].m_value && ASR::is_a<TraitDeferredPack_t>(*x.m_args[i].m_value)) {
                visit_TraitDeferredPack(*ASR::down_cast<TraitDeferredPack_t>(x.m_args[i].m_value));
            }
        }
        if (!check_external) return;
        visit_ttype(*typed_expr_type(x.m_args[0].m_value));
        auto *contract = ASRUtils::trait_runtime_contract(
            typed_expr_type(x.m_args[0].m_value));
        require_id(x.m_slot >= 0 && (size_t)x.m_slot < contract->n_slots,
            "asr.verify.trait_call.slot",
            "A runtime call must select a declared slot");
        auto *procedure = verify_runtime_trait_slot(*contract, x.m_slot, x.base.base.loc);
        require_id(
                ASRUtils::symbol_get_past_external(x.m_name) ==
                    &procedure->base,
            "asr.verify.trait_call.slot",
            "A runtime call must name the canonical interface at its view's slot");
    }

    void visit_TraitFunctionCall(const TraitFunctionCall_t &x) {
        verify_trait_call(x);
        FunctionCall_t call{};
        call.base.base.loc = x.base.base.loc;
        call.m_name = x.m_name;
        call.m_args = x.m_args;
        call.n_args = x.n_args;
        call.m_type = x.m_type;
        visit_FunctionCall(call);
    }

    // The scoped generic binder declared as `name` in an enclosing scope.
    symbol_t *declared_trait_binder(const std::string &name) {
        for (SymbolTable *scope = current_symtab; scope; scope = scope->parent) {
            for (const auto &entry : scope->get_scope()) {
                if (!ASR::is_a<TraitConstraint_t>(*entry.second)) continue;
                auto *parameter = ASRUtils::symbol_get_past_external(
                    ASR::down_cast<TraitConstraint_t>(entry.second)->m_parameter);
                if (parameter && name == ASRUtils::symbol_name(parameter)) return parameter;
            }
        }
        return nullptr;
    }

    void visit_DeferredMethodCall(const DeferredMethodCall_t &x) {
        require_id(_inside_template,
            "asr.verify.deferred_method_call.scope",
            "A deferred type-bound call may exist only within a checked generic definition");
        require_id(x.m_name && x.m_dt && x.m_type && x.n_type_arguments &&
                x.m_type_arguments && ASRUtils::is_class_type(
                    ASRUtils::extract_type(ASRUtils::expr_type(x.m_dt))),
            "asr.verify.deferred_method_call.fields",
            "A deferred type-bound call requires a generic binding, its type arguments, "
            "a polymorphic object and a result type");
        BaseWalkVisitor<VerifyVisitor>::visit_DeferredMethodCall(x);
        if (!check_external) return;
        auto *binding = ASRUtils::symbol_get_past_external(x.m_name);
        auto *generic = binding && ASR::is_a<StructMethodDeclaration_t>(*binding)
            ? ASRUtils::binding_generic(*ASR::down_cast<StructMethodDeclaration_t>(binding))
            : nullptr;
        bool deferred = false;
        for (size_t i = 0; i < x.n_type_arguments; i++) {
            deferred |= ASR::is_a<TypeParameter_t>(*x.m_type_arguments[i]);
        }
        auto *declared = ASRUtils::symbol_get_past_external(
            ASRUtils::get_struct_sym_from_struct_expr(x.m_dt));
        bool definition = declared && ASR::is_a<Struct_t>(*declared) &&
            ASRUtils::generic_type_definition_metadata(*ASR::down_cast<Struct_t>(declared));
        auto *method = binding && ASR::is_a<StructMethodDeclaration_t>(*binding)
            ? ASR::down_cast<StructMethodDeclaration_t>(binding) : nullptr;
        bool open = method && ASRUtils::binding_member_tuples(*method).empty();
        require_id(generic && generic->n_args == x.n_type_arguments &&
                (!open || ASRUtils::binding_open_slot_parameters(*method)) &&
                (definition || (deferred && (open
                    ? ASRUtils::open_slot_binding(declared, method->m_name) != nullptr
                    : ASRUtils::member_slot_binding(declared, method->m_name, 0) != nullptr))),
            "asr.verify.deferred_method_call.binding",
            "A deferred type-bound call names a generic binding with member or open "
            "slots, through an object of a generic type's definition or with deferred "
            "type arguments for its type parameters");
    }

    template <typename T>
    void verify_trait_deferred_call_common(const T &x, bool is_function) {
        require_id(x.n_args > 0 && x.m_args && x.m_args[0].m_value &&
                typed_expr_type(x.m_args[0].m_value) &&
                ASR::is_a<TraitObjectType_t>(*typed_expr_type(x.m_args[0].m_value)) &&
                x.n_type_arguments && x.m_type_arguments,
            "asr.verify.trait_deferred_call.fields",
            "A deferred member call requires a borrowed view and its type arguments");
        require_id(_inside_template,
            "asr.verify.trait_deferred_call.scope",
            "A deferred member call may exist only within a checked generic definition");
        if (!check_external) return;
        auto *contract = ASRUtils::trait_runtime_contract(typed_expr_type(x.m_args[0].m_value));
        require_id(x.m_family >= 0 && (size_t)x.m_family < contract->n_slots &&
                contract->m_slots && contract->m_slots[x.m_family].n_type_arguments ==
                    x.n_type_arguments,
            "asr.verify.trait_deferred_call.family",
            "A deferred member call must name a member family of its view's contract");
        auto &head = contract->m_slots[x.m_family];
        verify_runtime_trait_slot(*contract, x.m_family, x.base.base.loc);
        for (int64_t i = 0; i < x.m_family; i++) {
            require_id(!ASRUtils::trait_slots_same_family(contract->m_slots[i], head),
                "asr.verify.trait_deferred_call.family",
                "A deferred member call must name the first slot of its family");
        }
        auto *message = ASRUtils::trait_method_function(head.m_origins[0]);
        auto *method = ASRUtils::trait_method_template(*message);
        // The view is the message's receiver or its dispatch argument.
        std::vector<size_t> message_args = ASRUtils::trait_compared_arguments(*message);
        require_id(x.n_type_arguments == method->n_args && x.n_args == message_args.size() + 1,
            "asr.verify.trait_deferred_call.signature",
            "A deferred member call must supply every binder and message argument");
        std::map<std::string, std::string> binders;
        for (size_t i = 0; i < x.n_type_arguments; i++) {
            auto *type = x.m_type_arguments[i];
            auto *binder = ASR::is_a<TypeParameter_t>(*type) ? declared_trait_binder(
                ASR::down_cast<TypeParameter_t>(type)->m_param) : nullptr;
            auto *set = binder ? ASRUtils::trait_parameter_type_set(binder) : nullptr;
            require_id(set && set == ASRUtils::trait_parameter_type_set(
                    method->m_symtab->get_symbol(method->m_args[i])),
                "asr.verify.trait_deferred_call.type_arguments",
                "Deferred member types must be scoped binders of the message's exact type-set traits");
            binders[method->m_args[i]] = ASR::down_cast<TypeParameter_t>(type)->m_param;
        }
        auto deferred = [&](ttype_t *formal, ttype_t *actual) {
            if (!formal || !actual || ASRUtils::extract_n_dims_from_ttype(formal) !=
                    ASRUtils::extract_n_dims_from_ttype(actual)) return false;
            formal = ASRUtils::extract_type(formal);
            actual = ASRUtils::extract_type(actual);
            if (!ASR::is_a<TypeParameter_t>(*formal)) {
                return ASRUtils::types_equal(formal, actual, nullptr, nullptr);
            }
            auto binder = binders.find(ASR::down_cast<TypeParameter_t>(formal)->m_param);
            return binder != binders.end() && ASR::is_a<TypeParameter_t>(*actual) &&
                binder->second == ASR::down_cast<TypeParameter_t>(actual)->m_param;
        };
        for (size_t i = 0; i < message_args.size(); i++) {
            auto *msg_arg_sym = ASR::down_cast<ASR::Variable_t>(
                ASR::down_cast<ASR::Var_t>(message->m_args[message_args[i]])->m_v);
            if (!x.m_args[i + 1].m_value &&
                    msg_arg_sym->m_presence == ASR::presenceType::Optional) {
                continue;
            }
            require_id(x.m_args[i + 1].m_value && deferred(
                    typed_expr_type(message->m_args[message_args[i]]),
                    typed_expr_type(x.m_args[i + 1].m_value)),
                "asr.verify.trait_deferred_call.signature",
                "A deferred member argument must have its message type with deferred binders");
        }
        if constexpr (std::is_same_v<T, TraitDeferredCall_t>) {
            require_id(is_function && x.m_type && message->m_return_var &&
                    deferred(typed_expr_type(message->m_return_var), x.m_type),
                "asr.verify.trait_deferred_call.signature",
                "A deferred member call's result must be its message result with deferred binders");
        } else {
            require_id(!is_function && !message->m_return_var,
                "asr.verify.trait_deferred_call.signature",
                "A deferred member subroutine call must target a subroutine message");
        }
    }

    void visit_TraitDeferredCall(const TraitDeferredCall_t &x) {
        require_id(x.m_type != nullptr,
            "asr.verify.trait_deferred_call.fields",
            "A deferred member call requires a borrowed view, its type arguments and a result type");
        BaseWalkVisitor<VerifyVisitor>::visit_TraitDeferredCall(x);
        verify_trait_deferred_call_common(x, true);
    }

    void visit_TraitDeferredSubroutineCall(const TraitDeferredSubroutineCall_t &x) {
        BaseWalkVisitor<VerifyVisitor>::visit_TraitDeferredSubroutineCall(x);
        verify_trait_deferred_call_common(x, false);
    }

    void visit_TraitSubroutineCall(const TraitSubroutineCall_t &x) {
        verify_trait_call(x);
        SubroutineCall_t call{};
        call.base.base.loc = x.base.base.loc;
        call.m_name = x.m_name;
        call.m_args = x.m_args;
        call.n_args = x.n_args;
        bool saved = _inside_trait_subroutine;
        _inside_trait_subroutine = true;
        visit_SubroutineCall(call);
        _inside_trait_subroutine = saved;
    }

    // Raises the mismatch `m` as a verifier error under `prefix`.
    void require_conforming(const ASRUtils::InterfaceMismatch &m,
            const std::string &prefix, const Location &loc) {
        require_with_loc_id(!m.mismatch, prefix + "." + m.code, m.message, loc);
    }

    void verify_binding_override(const StructMethodDeclaration_t &x,
            ASR::Function_t *proc) {
        if (!check_external) return;
        ASR::StructMethodDeclaration_t *base_decl =
            ASRUtils::overridden_binding(x);
        if (base_decl == nullptr) return;
        ASR::symbol_t *base_sym =
            ASRUtils::symbol_get_past_external(base_decl->m_proc);
        if (base_sym == nullptr || !ASR::is_a<ASR::Function_t>(*base_sym)) {
            return;
        }
        std::string what = "Type bound procedure '" + std::string(x.m_name) +
            "' overriding '" +
            std::string(ASR::down_cast<ASR::Function_t>(base_sym)->m_name) +
            "'";
        require_conforming(
            ASRUtils::binding_override_mismatch(x, proc, what, check_external),
            "asr.verify.binding_override", x.base.base.loc);
    }

    // A procedure's dummy variables and its result variable are declared by
    // the procedure itself. One that resolves in an enclosing scope instead
    // is a host variable the procedure would then write through as if it
    // owned it. A dummy procedure is exempt: it names the procedure symbol
    // itself, which lives where that procedure was declared.
    void require_own_symbol(ASR::expr_t *e, const std::string &owner,
            const std::string &what) {
        if (e == nullptr || !ASR::is_a<ASR::Var_t>(*e)) return;
        ASR::symbol_t *sym = ASR::down_cast<ASR::Var_t>(e)->m_v;
        if (sym == nullptr || !ASR::is_a<ASR::Variable_t>(*sym)) return;
        require_with_loc_id(
            ASRUtils::symbol_parent_symtab(sym) == current_symtab,
            "asr.verify.function.argument_declared_locally",
            "The " + what + " of '" + owner + "', '" +
            std::string(ASRUtils::symbol_name(sym)) +
            "', is not declared in it",
            e->base.loc);
    }

    // An elemental procedure is defined on scalars and applied elementwise,
    // which is what lets a caller pass arrays of any shape to it. A dummy
    // argument that is itself an array leaves that rewrite with no shape to
    // agree on.
    void verify_elemental_arguments(const Function_t &x) {
        if (!ASRUtils::get_FunctionType(x)->m_elemental) return;
        for (size_t i = 0; i < x.n_args; i++) {
            ASR::ttype_t *type = typed_expr_type(x.m_args[i]);
            if (type == nullptr) continue;
            require_id(!ASRUtils::is_array(type),
                "asr.verify.function.elemental_arguments_scalar",
                "Elemental procedure '" + std::string(x.m_name) +
                "' declares argument " + std::to_string(i + 1) +
                " as an array");
        }
    }

    static ASR::memory_spaceType array_memory_space(ASR::ttype_t *type) {
        ASR::ttype_t *base =
            ASRUtils::type_get_past_allocatable_pointer(type);
        if (ASR::is_a<ASR::Array_t>(*base)) {
            return ASR::down_cast<ASR::Array_t>(base)->m_memory_space;
        }
        return ASR::memory_spaceType::Global;
    }

    // Whether a scope belongs to code the host runs, which has one flat
    // memory and so knows only the Global space. Everything device_partition
    // did not take is host code, the clones the memory space pass makes for
    // the device included.
    static bool is_host_only_scope(SymbolTable *symtab) {
        while (symtab) {
            ASR::asr_t *owner = symtab->asr_owner;
            if (owner && ASR::is_a<ASR::symbol_t>(*owner)) {
                ASR::symbol_t *sym = ASR::down_cast<ASR::symbol_t>(owner);
                if (ASRUtils::runs_on_device(sym)) return false;
            }
            symtab = symtab->parent;
        }
        return true;
    }

    // The memory space of an array is part of a routine's interface, so the
    // signature and the dummy it describes have to name the same one. A code
    // generator that qualifies a parameter from one and indexes it from the
    // other would otherwise read the wrong memory.
    void verify_argument_memory_spaces(const Function_t &x) {
        ASR::FunctionType_t *ftype = ASRUtils::get_FunctionType(x);
        for (size_t i = 0; i < x.n_args && i < ftype->n_arg_types; i++) {
            if (!ASR::is_a<ASR::Var_t>(*x.m_args[i])) continue;
            ASR::symbol_t *arg_sym =
                ASR::down_cast<ASR::Var_t>(x.m_args[i])->m_v;
            if (!arg_sym || !ASR::is_a<ASR::Variable_t>(*arg_sym)) continue;
            ASR::ttype_t *declared =
                ASR::down_cast<ASR::Variable_t>(arg_sym)->m_type;
            if (!declared || !ftype->m_arg_types[i]) continue;
            if (!ASRUtils::is_array(declared) ||
                    !ASRUtils::is_array(ftype->m_arg_types[i])) {
                continue;
            }
            require(array_memory_space(declared)
                        == array_memory_space(ftype->m_arg_types[i]),
                "Argument " + std::to_string(i + 1) + " of `"
                    + std::string(x.m_name) + "` is declared in a different "
                    "memory space than its signature gives it");
        }
    }

    // An assumed-length or deferred-length character scalar dummy, or an
    // assumed-length explicit-shape or assumed-size character array dummy,
    // of a BIND(C) procedure is passed as a C descriptor, which carries its
    // length, so its characters are not plain C characters of length 1.
    void verify_bindc_string_descriptor_dummies(const Function_t &x) {
        ASR::FunctionType_t *ftype = ASRUtils::get_FunctionType(x);
        for (size_t i = 0; i < x.n_args; i++) {
            if (!ASR::is_a<ASR::Var_t>(*x.m_args[i])) continue;
            ASR::symbol_t *arg_sym = ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::Var_t>(x.m_args[i])->m_v);
            if (!arg_sym) {
                require(!check_external,
                    "Argument " + std::to_string(i + 1) + " of `"
                        + std::string(x.m_name)
                        + "` references an unresolved external symbol");
                continue;
            }
            if (!ASR::is_a<ASR::Variable_t>(*arg_sym)) continue;
            ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(arg_sym);
            if (!ASRUtils::is_bindc_string_dummy_with_descriptor(*ftype, *v)) {
                continue;
            }
            require_with_loc(ASRUtils::get_string_type(v->m_type)
                    ->m_physical_type == ASR::DescriptorString,
                "Assumed-length or deferred-length character dummy `" +
                std::string(v->m_name) +
                "` of bind(c) procedure `" + std::string(x.m_name) +
                "` must have string physical type \"DescriptorString\"",
                x.m_args[i]->base.loc);
        }
    }

    // The number of character dummies of `fn` that are passed with a hidden
    // length (ASRUtils::is_string_dummy_with_hidden_length). Their hidden
    // lengths are its last that many dummies.
    static size_t count_hidden_string_lengths(const Function_t &fn) {
        size_t n = 0;
        for (size_t i = 0; i < fn.n_args; i++) {
            if (ASRUtils::is_string_dummy_with_hidden_length(fn, fn.m_args[i])) {
                n++;
            }
        }
        return n;
    }

    // A template is only compiled once it is instantiated, and the
    // string_length_arguments pass leaves it alone.
    static bool is_in_template(SymbolTable *symtab) {
        for (; symtab != nullptr; symtab = symtab->parent) {
            ASR::asr_t *owner = symtab->asr_owner;
            if (owner && ASR::is_a<ASR::symbol_t>(*owner) &&
                    (ASR::is_a<ASR::Template_t>(*ASR::down_cast<ASR::symbol_t>(owner)) ||
                     ASR::is_a<ASR::Requirement_t>(*ASR::down_cast<ASR::symbol_t>(owner)))) {
                return true;
            }
        }
        return false;
    }

    // The hidden length dummy of each character dummy of `fn` that has one,
    // by the character dummy's position, once string_length_arguments has
    // appended them.
    std::map<size_t, symbol_t*> hidden_string_lengths(const Function_t &fn) const {
        std::map<size_t, symbol_t*> lengths;
        size_t n_explicit = explicit_argument_count(fn);
        for (size_t i = 0, k = n_explicit; i < n_explicit && n_explicit < fn.n_args; i++) {
            if (!ASRUtils::is_string_dummy_with_hidden_length(fn, fn.m_args[i])) continue;
            if (k < fn.n_args && ASR::is_a<ASR::Var_t>(*fn.m_args[k])) {
                lengths[i] = ASRUtils::symbol_get_past_external(
                    ASR::down_cast<ASR::Var_t>(fn.m_args[k])->m_v);
            }
            k++;
        }
        return lengths;
    }

    // The arguments of `fn` before its hidden character lengths: all of them
    // before the string_length_arguments pass has run, after it all but the
    // one it appends for each character dummy passed with a hidden length
    // (ASRVerifyOptions::string_length_arguments says which).
    size_t explicit_argument_count(const Function_t &fn) const {
        size_t n_hidden = check_string_length_arguments
            ? count_hidden_string_lengths(fn) : 0;
        return n_hidden <= fn.n_args ? fn.n_args - n_hidden : fn.n_args;
    }

    static bool is_hidden_string_length_type(ASR::ttype_t *t) {
        return t != nullptr && ASR::is_a<ASR::Integer_t>(*t) &&
            ASR::down_cast<ASR::Integer_t>(t)->m_kind == 8;
    }

    // After the string_length_arguments pass, each character dummy passed
    // with a hidden length has it: the n-th one, in the order of the
    // dummies, is the n-th of the `integer(8), value, intent(in)` dummies
    // that end the argument list.
    void verify_hidden_string_lengths(const Function_t &x) {
        size_t n_hidden = count_hidden_string_lengths(x);
        if (n_hidden == 0 || is_in_template(x.m_symtab)) return;
        std::string func_name = x.m_name;
        require_id(x.n_args >= 2 * n_hidden,
            "asr.verify.function.hidden_string_length_missing",
            "Function '" + func_name + "' has " + std::to_string(n_hidden) +
            " character dummies passed with a hidden length, but not as many "
            "hidden length dummies");
        size_t first_hidden = x.n_args - n_hidden;
        size_t j = first_hidden;
        for (size_t i = 0; i < x.n_args; i++) {
            if (!ASRUtils::is_string_dummy_with_hidden_length(x, x.m_args[i])) {
                continue;
            }
            require_id(i < first_hidden,
                "asr.verify.function.hidden_string_length_missing",
                "Function '" + func_name + "': the hidden length dummies "
                "must follow all character dummies");
            ASR::symbol_t *hidden = ASR::is_a<ASR::Var_t>(*x.m_args[j])
                ? ASR::down_cast<ASR::Var_t>(x.m_args[j])->m_v : nullptr;
            ASR::Variable_t *hidden_var = hidden && ASR::is_a<ASR::Variable_t>(*hidden)
                ? ASR::down_cast<ASR::Variable_t>(hidden) : nullptr;
            require_with_loc_id(hidden_var != nullptr &&
                    is_hidden_string_length_type(hidden_var->m_type) &&
                    hidden_var->m_value_attr &&
                    hidden_var->m_intent == ASR::intentType::In &&
                    hidden_var->m_presence == ASR::presenceType::Required,
                "asr.verify.function.hidden_string_length_missing",
                "Function '" + func_name + "': dummy " + std::to_string(j + 1) +
                " must be the hidden `integer(8), value, intent(in)` length of "
                "character dummy " + std::to_string(i + 1),
                x.m_args[i]->base.loc);
            ASR::String_t *str = ASRUtils::get_string_type(
                ASRUtils::expr_type(x.m_args[i]));
            require_with_loc_id(str->m_len_kind !=
                    ASR::string_length_kindType::AssumedLength,
                "asr.verify.function.hidden_string_length_missing",
                "Function '" + func_name + "': assumed-length character dummy " +
                std::to_string(i + 1) + " must take its length from its hidden "
                "length dummy",
                x.m_args[i]->base.loc);
            j++;
        }
    }

    // After the string_length_arguments pass, a call passes the hidden length
    // of each character argument that has one.
    template <typename T>
    void verify_hidden_string_length_actuals(const T &x) {
        ASR::symbol_t *s = ASRUtils::symbol_get_past_external(x.m_name);
        if (s && ASR::is_a<ASR::StructMethodDeclaration_t>(*s)) {
            s = ASR::down_cast<ASR::StructMethodDeclaration_t>(s)->m_proc;
        } else if (s && ASR::is_a<ASR::Variable_t>(*s)) {
            s = ASR::down_cast<ASR::Variable_t>(s)->m_type_declaration;
        }
        if (s) s = ASRUtils::symbol_get_past_external(s);
        if (s == nullptr || !ASR::is_a<ASR::Function_t>(*s)) return;
        ASR::Function_t *fn = ASR::down_cast<ASR::Function_t>(s);
        size_t n_hidden = count_hidden_string_lengths(*fn);
        if (n_hidden == 0 || is_in_template(current_symtab)) return;
        require_id(x.n_args == fn->n_args,
            "asr.verify.call.hidden_string_length_missing",
            "Call to '" + std::string(fn->m_name) + "' must pass the hidden "
            "length of each of its " + std::to_string(n_hidden) +
            " character arguments");
        for (size_t i = fn->n_args - n_hidden; i < x.n_args; i++) {
            require_with_loc_id(x.m_args[i].m_value != nullptr &&
                    is_hidden_string_length_type(
                        ASRUtils::expr_type(x.m_args[i].m_value)),
                "asr.verify.call.hidden_string_length_missing",
                "Call to '" + std::string(fn->m_name) + "': argument " +
                std::to_string(i + 1) + " must be the `integer(8)` length of "
                "a character argument",
                x.m_args[i].loc);
        }
    }

    static bool is_symtab_inside(const SymbolTable *st,
            const SymbolTable *root) {
        while (st != nullptr) {
            if (st == root) return true;
            st = st->parent;
        }
        return false;
    }

    static bool is_mutable_nonlocal(const ASR::Variable_t *v,
            const SymbolTable *fn_symtab) {
        if (v->m_storage == ASR::storage_typeType::Parameter) {
            return false;
        }
        return !is_symtab_inside(v->m_parent_symtab, fn_symtab) ||
            v->m_storage == ASR::storage_typeType::Save ||
            v->m_storage == ASR::storage_typeType::Threadprivate ||
            v->m_common_block != nullptr;
    }

    static const ASR::Var_t *unwrap_assignment_root_var(const ASR::expr_t *e) {
        while (e != nullptr) {
            switch (e->type) {
                case ASR::exprType::Var:
                    return ASR::down_cast<ASR::Var_t>(e);
                case ASR::exprType::ArrayItem:
                    e = ASR::down_cast<ASR::ArrayItem_t>(e)->m_v;
                    break;
                case ASR::exprType::ArraySection:
                    e = ASR::down_cast<ASR::ArraySection_t>(e)->m_v;
                    break;
                case ASR::exprType::ArrayPhysicalCast:
                    e = ASR::down_cast<ASR::ArrayPhysicalCast_t>(e)->m_arg;
                    break;
                case ASR::exprType::BufferCast:
                    e = ASR::down_cast<ASR::BufferCast_t>(e)->m_arg;
                    break;
                case ASR::exprType::StructInstanceMember:
                    e = ASR::down_cast<ASR::StructInstanceMember_t>(e)->m_v;
                    break;
                case ASR::exprType::UnionInstanceMember:
                    e = ASR::down_cast<ASR::UnionInstanceMember_t>(e)->m_v;
                    break;
                case ASR::exprType::StringSection:
                    e = ASR::down_cast<ASR::StringSection_t>(e)->m_arg;
                    break;
                case ASR::exprType::StringItem:
                    e = ASR::down_cast<ASR::StringItem_t>(e)->m_arg;
                    break;
                case ASR::exprType::ComplexRe:
                    e = ASR::down_cast<ASR::ComplexRe_t>(e)->m_arg;
                    break;
                case ASR::exprType::ComplexIm:
                    e = ASR::down_cast<ASR::ComplexIm_t>(e)->m_arg;
                    break;
                default:
                    return nullptr;
            }
        }
        return nullptr;
    }

    void verify_purity_symtab(const SymbolTable *st, const std::string &func_name) {
        if (st == nullptr) return;
        for (auto &item : st->get_scope()) {
            if (ASR::is_a<ASR::Variable_t>(*item.second)) {
                ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(item.second);
                require_with_loc_id(
                    v->m_storage != ASR::storage_typeType::Save &&
                    v->m_storage != ASR::storage_typeType::Threadprivate &&
                    v->m_common_block == nullptr,
                    "asr.verify.function.purity_persistent_var",
                    "Function '" + func_name + "' marked deterministic or "
                    "side_effect_free cannot contain SAVE, THREADPRIVATE, or "
                    "COMMON variable '" + std::string(v->m_name) + "'",
                    v->base.base.loc);
            } else if (ASR::is_a<ASR::Block_t>(*item.second)) {
                verify_purity_symtab(
                    ASR::down_cast<ASR::Block_t>(item.second)->m_symtab,
                    func_name);
            } else if (ASR::is_a<ASR::AssociateBlock_t>(*item.second)) {
                verify_purity_symtab(
                    ASR::down_cast<ASR::AssociateBlock_t>(item.second)->m_symtab,
                    func_name);
            }
        }
    }

    void verify_purity_flags(const Function_t &x) {
        if (!x.m_deterministic && !x.m_side_effect_free) return;
        if (ASRUtils::is_defined_elsewhere(x) || x.n_body == 0) return;
        if (is_in_template(x.m_symtab)) return;
        ASR::FunctionType_t *ftype = ASRUtils::get_FunctionType(x);
        if (ftype->m_deftype != ASR::deftypeType::Implementation ||
                ftype->m_abi != ASR::abiType::Source) {
            return;
        }
        std::string func_name = x.m_name;
        verify_purity_symtab(x.m_symtab, func_name);

        struct PurityVerifier : ASRUtils::BlockBodyWalkVisitor<PurityVerifier> {
            VerifyVisitor &verifier;
            const Function_t &fn;
            std::string func_name;
            PurityVerifier(VerifyVisitor &v, const Function_t &f)
                : verifier(v), fn(f), func_name(f.m_name) {}

            void fail_stmt(const Location &loc, const char *kind) {
                ASRUtils::require_impl(false,
                    "asr.verify.function.purity_forbidden_stmt",
                    "Function '" + func_name + "' marked deterministic or "
                    "side_effect_free cannot contain " + std::string(kind),
                    loc, verifier.diagnostics);
            }

            void visit_Print(const ASR::Print_t &s) { fail_stmt(s.base.base.loc, "Print"); }
            void visit_FileOpen(const ASR::FileOpen_t &s) { fail_stmt(s.base.base.loc, "FileOpen"); }
            void visit_FileClose(const ASR::FileClose_t &s) { fail_stmt(s.base.base.loc, "FileClose"); }
            void visit_FileRead(const ASR::FileRead_t &s) { fail_stmt(s.base.base.loc, "FileRead"); }
            void visit_FileWrite(const ASR::FileWrite_t &s) { fail_stmt(s.base.base.loc, "FileWrite"); }
            void visit_FileBackspace(const ASR::FileBackspace_t &s) { fail_stmt(s.base.base.loc, "FileBackspace"); }
            void visit_FileRewind(const ASR::FileRewind_t &s) { fail_stmt(s.base.base.loc, "FileRewind"); }
            void visit_FileEndfile(const ASR::FileEndfile_t &s) { fail_stmt(s.base.base.loc, "FileEndfile"); }
            void visit_FileInquire(const ASR::FileInquire_t &s) { fail_stmt(s.base.base.loc, "FileInquire"); }
            void visit_Flush(const ASR::Flush_t &s) { fail_stmt(s.base.base.loc, "Flush"); }
            void visit_Stop(const ASR::Stop_t &s) { fail_stmt(s.base.base.loc, "Stop"); }

            void visit_ArraySize(const ASR::ArraySize_t &s) {
                if (s.m_value != nullptr) return;
                BlockBodyWalkVisitor::visit_ArraySize(s);
            }
            void visit_ArrayBound(const ASR::ArrayBound_t &s) {
                if (s.m_value != nullptr) return;
                BlockBodyWalkVisitor::visit_ArrayBound(s);
            }
            void visit_StringLen(const ASR::StringLen_t &s) {
                if (s.m_value != nullptr) return;
                BlockBodyWalkVisitor::visit_StringLen(s);
            }

            void visit_Var(const ASR::Var_t &s) {
                if (!fn.m_deterministic) return;
                ASR::symbol_t *sym = ASRUtils::symbol_get_past_external(s.m_v);
                if (sym && ASR::is_a<ASR::Variable_t>(*sym)) {
                    ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(sym);
                    if (is_mutable_nonlocal(v, fn.m_symtab)) {
                        ASRUtils::require_impl(false,
                            "asr.verify.function.deterministic_nonlocal_var",
                            "Function '" + func_name + "' marked deterministic "
                            "cannot reference mutable non-local variable '" +
                            std::string(v->m_name) + "'",
                            s.base.base.loc, verifier.diagnostics);
                    }
                }
            }

            void visit_Assignment(const ASR::Assignment_t &s) {
                if (fn.m_side_effect_free) {
                    if (const ASR::Var_t *rv = unwrap_assignment_root_var(s.m_target)) {
                        ASR::symbol_t *sym = ASRUtils::symbol_get_past_external(rv->m_v);
                        if (sym && ASR::is_a<ASR::Variable_t>(*sym)) {
                            ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(sym);
                            if (is_mutable_nonlocal(v, fn.m_symtab)) {
                                ASRUtils::require_impl(false,
                                    "asr.verify.function.side_effect_free_nonlocal_write",
                                    "Function '" + func_name + "' marked side_effect_free "
                                    "cannot assign to mutable non-local variable '" +
                                    std::string(v->m_name) + "'",
                                    s.base.base.loc, verifier.diagnostics);
                            }
                        }
                    }
                }
                BlockBodyWalkVisitor::visit_Assignment(s);
            }
        };

        PurityVerifier pv(*this, x);
        for (size_t i = 0; i < x.n_body; i++) {
            pv.visit_stmt(*x.m_body[i]);
        }
    }

    void visit_Function(const Function_t &x) {
        bool check_intrinsic_function_copy = check_intrinsic_function;
        bool skip_body = skip_bodies_defined_elsewhere
                && ASRUtils::is_defined_elsewhere(x);
        if (skip_body) {
            check_intrinsic_function = false;
        }
        std::vector<std::string> function_dependencies_copy = function_dependencies;
        function_dependencies.clear();
        function_dependencies.reserve(x.n_dependencies);
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_symtab != nullptr,
            "The Function::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The Function::m_symtab->parent is not the right parent");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The X::m_symtab::asr_owner must point to X");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "Function::m_symtab->counter must be unique");
        require(ASRUtils::symbol_symtab(down_cast<symbol_t>(current_symtab->asr_owner)) == current_symtab,
            "The asr_owner invariant failed");
        require(x.m_name, "Function name is required");
        std::string func_name = x.m_name;
        require(x.m_function_signature,
                    "Type signature is required for `" + func_name + "`");
        if (check_external && ASRUtils::get_FunctionType(x)->m_is_restriction) {
            bool numeric = false, recorded = false;
            for (const auto &entry : parent_symtab->get_scope()) {
                if (!ASR::is_a<ASR::TraitConstraint_t>(*entry.second)) continue;
                auto *constraint = ASR::down_cast<ASR::TraitConstraint_t>(entry.second);
                auto *trait = ASRUtils::symbol_get_past_external(constraint->m_trait);
                if (trait && ASR::is_a<ASR::Trait_t>(*trait)) {
                    numeric |= ASR::down_cast<ASR::Trait_t>(trait)->m_kind ==
                        ASR::trait_kindType::IntrinsicTypeSet;
                }
                for (size_t i = 0; i < constraint->n_requirements; i++) {
                    recorded |= constraint->m_requirements[i].m_procedure == &x.base;
                }
                for (size_t i = 0; i < constraint->n_intrinsic_requirements; i++) {
                    recorded |= constraint->m_intrinsic_requirements[i].m_procedure == &x.base;
                }
            }
            // The function of a generic requirement is recorded, through its
            // Template, by the enclosing generic's constraint.
            auto *owner = parent_symtab->asr_owner;
            if (!recorded && owner && ASR::is_a<ASR::symbol_t>(*owner) &&
                    ASR::is_a<ASR::Template_t>(*ASR::down_cast<ASR::symbol_t>(owner)) &&
                    ASRUtils::trait_method_function(ASR::down_cast<ASR::symbol_t>(owner)) == &x &&
                    parent_symtab->parent) {
                for (const auto &entry : parent_symtab->parent->get_scope()) {
                    if (!ASR::is_a<ASR::TraitConstraint_t>(*entry.second)) continue;
                    auto *constraint = ASR::down_cast<ASR::TraitConstraint_t>(entry.second);
                    for (size_t i = 0; i < constraint->n_requirements; i++) {
                        recorded |= ASRUtils::symbol_get_past_external(
                            constraint->m_requirements[i].m_procedure) ==
                            ASR::down_cast<ASR::symbol_t>(owner);
                    }
                }
            }
            require_id(!numeric || recorded, "asr.verify.type_set.restriction_record",
                "A type-set restriction must have an explicit capability proof");
        }
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        if (!skip_body) {
            for (auto &a : x.m_symtab->get_scope()) {
                LCOMPILERS_ASSERT(a.second);
                this->visit_symbol(*a.second);
            }
        }
        visit_ttype(*x.m_function_signature);
        for (size_t i=0; i<x.n_args; i++) {
            LCOMPILERS_ASSERT(x.m_args[i]);
            require_own_symbol(x.m_args[i], func_name,
                "dummy argument " + std::to_string(i + 1));
            if (skip_body && ASR::is_a<ASR::Var_t>(*x.m_args[i])) {
                ASR::symbol_t *arg_sym = ASR::down_cast<ASR::Var_t>(x.m_args[i])->m_v;
                if (arg_sym != nullptr && ASRUtils::symbol_parent_symtab(arg_sym) == current_symtab) {
                    this->visit_symbol(*arg_sym);
                }
            }
            visit_expr(*x.m_args[i]);
        }
        if (ASRUtils::has_trait_out_cleanup(x) ||
                ASRUtils::has_trait_component_cleanup(x.m_symtab)) {
            require_id(!ASRUtils::get_FunctionType(x)->m_pure &&
                    !x.m_side_effect_free && !x.m_deterministic,
                "asr.verify.trait_component.cleanup_effects",
                "Trait ownership cleanup must retain its unchecked dynamic lifecycle effects");
        }
        if (!skip_body) {
            for (size_t i=0; i<x.n_body; i++) {
                LCOMPILERS_ASSERT(x.m_body[i]);
                visit_stmt(*x.m_body[i]);
            }
        }
        if (check_external && (x.m_side_effect_free || x.m_deterministic)) {
            bool own_effects = ASR::has_trait_lifecycle_effects(x.m_body, x.n_body);
            require_id(!own_effects,
                "asr.verify.trait_owner.lifecycle_effects",
                "Trait lifecycle operations must retain their unchecked dynamic effects");
            // A loaded procedure retains what its own compilation could see;
            // overrides compiled here may add to what it reaches.
            if (!own_effects && !in_loaded_module(x.m_symtab) &&
                    ASR::TraitLifecycleSummary::analyzable(x)) {
                trait_lifecycle_callers.push_back(&x);
            }
        }
        if (x.m_return_var) {
            require_own_symbol(x.m_return_var, func_name, "result variable");
            if (skip_body && ASR::is_a<ASR::Var_t>(*x.m_return_var)) {
                ASR::symbol_t *ret_sym = ASR::down_cast<ASR::Var_t>(x.m_return_var)->m_v;
                if (ret_sym != nullptr && ASRUtils::symbol_parent_symtab(ret_sym) == current_symtab) {
                    this->visit_symbol(*ret_sym);
                }
            }
            visit_expr(*x.m_return_var);
        }
        // A function has a result variable, which code generators lower its
        // result from, so that it agrees with its procedure type.
        require(ASR::is_a<ASR::FunctionType_t>(*x.m_function_signature) && (
                (ASR::down_cast<ASR::FunctionType_t>(x.m_function_signature)
                    ->m_return_var_type == nullptr) == (x.m_return_var == nullptr)),
            "The function '" + func_name + "' must have a result variable "
            "exactly when its type has a result type");

        verify_unique_dependencies(x.m_dependencies, x.n_dependencies,
                                   x.m_name, x.base.base.loc);
        verify_elemental_arguments(x);
        verify_argument_memory_spaces(x);
        verify_bindc_string_descriptor_dummies(x);
        if (!skip_body) {
            verify_frames_bound(x.m_symtab, x.m_body, x.n_body);
            verify_purity_flags(x);
        }
        if (check_string_length_arguments) verify_hidden_string_lengths(x);
        if (x.m_gpu) verify_gpu_kernel_layout(x);
        require_id(!x.m_interface_body
                || ASRUtils::get_FunctionType(x)->m_deftype
                        == ASR::deftypeType::Interface,
            "asr.verify.function.interface_body_is_interface",
            "the interface body facts of function '" + std::string(x.m_name)
            + "' require an interface");

        // Get the x parent symtab.
        SymbolTable *x_parent_symtab = x.m_symtab->parent;

        // Dependencies of the function should be from function's parent symbol table.
        for( size_t i = 0; i < x.n_dependencies; i++ ) {
            std::string found_dep = x.m_dependencies[i];

            // Get the symbol of the found_dep.
            ASR::symbol_t* dep_sym = x_parent_symtab->resolve_symbol(found_dep);

            require(dep_sym != nullptr,
                            "Dependency " + found_dep +  " is inside symbol table " + std::string(x.m_name));
        }
        if (!skip_body) {
            // Check if there are unnecessary dependencies
            // present in the dependency list of the function
            for( size_t i = 0; i < x.n_dependencies; i++ ) {
                std::string found_dep = x.m_dependencies[i];
                require(std::find(function_dependencies.begin(), function_dependencies.end(), found_dep) != function_dependencies.end(),
                        "Function " + std::string(x.m_name) + " doesn't depend on " + found_dep +
                        " but is found in its dependency list.");
            }

            // Check if all the dependencies found are
            // present in the dependency list of the function
            for( auto& found_dep: function_dependencies ) {
                require(present(x.m_dependencies, x.n_dependencies, found_dep),
                        "Function " + std::string(x.m_name) + " depends on " + found_dep +
                        " but isn't found in its dependency list.");
            }
        }

        ASR::FunctionType_t *function_type =
            ASRUtils::get_FunctionType(x);
        require(function_type->n_arg_types == x.n_args,
            "Number of argument types in FunctionType must be exactly same as "
            "number of arguments in the function");
        if (ASRUtils::is_bare_implicit_interface(x)) {
            require_id(x.n_args == 0,
                "asr.verify.function.implicit_interface_has_no_args",
                "Function '" + func_name + "' has deftype ImplicitInterface, "
                "so it must have no dummy arguments");
            require_id(x.n_body == 0,
                "asr.verify.function.implicit_interface_has_no_body",
                "Function '" + func_name + "' has deftype ImplicitInterface, "
                "so it must have no body");
            require_id(function_type->m_abi == ASR::abiType::Source
                    || function_type->m_abi == ASR::abiType::ExternalUndefined,
                "asr.verify.function.implicit_interface_is_source",
                "Function '" + func_name + "' has deftype ImplicitInterface, "
                "so its abi must be Source or ExternalUndefined");
        }
        if (!diagnostics.has_error()) {
            for (size_t i = 0; i < x.n_args; i++) {
                ASR::ttype_t *argument_type =
                    typed_expr_type(x.m_args[i]);
                if (argument_type == nullptr
                        || is_procedure_type(argument_type)
                        || is_procedure_type(
                            function_type->m_arg_types[i])
                        || is_struct_like_type(argument_type)
                        || is_struct_like_type(
                            function_type->m_arg_types[i])) {
                    continue;
                }
                require_with_loc_id(
                    ASRUtils::check_equal_type(
                        function_type->m_arg_types[i], argument_type,
                        nullptr, type_context(x.m_args[i])),
                    "asr.verify.function.argument_type_matches_signature",
                    "Function argument type " +
                        ASRUtils::get_type_code(argument_type) +
                        " does not match signature type " +
                        ASRUtils::get_type_code(
                            function_type->m_arg_types[i]),
                    x.m_args[i]->base.loc);
            }

            // An implicit interface is synthesised from a bare `external`
            // declaration, so its signature carries an assumed return type
            // that no return variable corresponds to.
            bool is_implementation = function_type->m_deftype
                == ASR::deftypeType::Implementation;
            bool signature_has_return =
                function_type->m_return_var_type != nullptr;
            bool function_has_return = x.m_return_var != nullptr;
            if (is_implementation) {
                require_id(
                    signature_has_return == function_has_return,
                    "asr.verify.function.return_presence_matches_signature",
                    "Function return variable presence does not match "
                    "signature");
            }
            ASR::ttype_t *return_type =
                signature_has_return
                    ? typed_expr_type(x.m_return_var) : nullptr;
            if (return_type && !is_procedure_type(return_type)
                    && !is_procedure_type(
                        function_type->m_return_var_type)
                    && !is_struct_like_type(return_type)
                    && !is_struct_like_type(
                        function_type->m_return_var_type)) {
                require_with_loc_id(
                    ASRUtils::check_equal_type(
                        function_type->m_return_var_type, return_type,
                        nullptr, type_context(x.m_return_var)),
                    "asr.verify.function.return_type_matches_signature",
                    "Function return type " +
                        ASRUtils::get_type_code(return_type) +
                        " does not match signature type " +
                        ASRUtils::get_type_code(
                            function_type->m_return_var_type),
                    x.m_return_var->base.loc);
            }
        }

        visit_ttype(*x.m_function_signature);
        current_symtab = parent_symtab;
        function_dependencies = function_dependencies_copy;
        check_intrinsic_function = check_intrinsic_function_copy;
    }

    template <typename T>
    void visit_UserDefinedType(const T &x) {
        SymbolTable *parent_symtab = current_symtab;
        current_symtab = x.m_symtab;
        require(x.m_name != nullptr,
            "The Struct::m_name cannot be nullptr");
        require(x.m_symtab != nullptr,
            "The Struct::m_symtab cannot be nullptr");
        require(x.m_symtab->parent == parent_symtab,
            "The Struct::m_symtab->parent is not the right parent");
        require(x.m_symtab->asr_owner == (ASR::asr_t*)&x,
            "The X::m_symtab::asr_owner must point to X");
        require(id_symtab_map.find(x.m_symtab->counter) == id_symtab_map.end(),
            "Struct::m_symtab->counter must be unique");
        require(ASRUtils::symbol_symtab(down_cast<symbol_t>(current_symtab->asr_owner)) == current_symtab,
            "The asr_owner invariant failed");
        id_symtab_map[x.m_symtab->counter] = x.m_symtab;
        // A member name is how the rest of the compiler finds the member's
        // declaration, and every lookup of one that is not there has to
        // invent an answer.
        for (size_t i = 0; i < x.n_members; i++) {
            require_id(x.m_symtab->get_symbol(std::string(x.m_members[i]))
                    != nullptr,
                "asr.verify.user_defined_type.member_is_declared",
                "'" + std::string(x.m_name) + "' lists the member '" +
                std::string(x.m_members[i]) + "', which it does not declare");
        }
        std::vector<std::string> struct_dependencies;
        for (auto &a : x.m_symtab->get_scope()) {
            this->visit_symbol(*a.second);
            if( ASR::is_a<ASR::StructMethodDeclaration_t>(*a.second) ||
                ASR::is_a<ASR::GenericProcedure_t>(*a.second) ||
                ASR::is_a<ASR::Struct_t>(*a.second) ||
                ASR::is_a<ASR::Union_t>(*a.second) ||
                ASR::is_a<ASR::ExternalSymbol_t>(*a.second) ||
                ASR::is_a<ASR::CustomOperator_t>(*a.second) ||
                ASR::is_a<ASR::Function_t>(*a.second) ) {
                continue ;
            }
            if ( ASR::is_a<ASR::Variable_t>(*a.second) ) {
                ASR::Variable_t* var = ASR::down_cast<ASR::Variable_t>(a.second);
                if ( var->m_type_declaration ) {
                    struct_dependencies.push_back(
                        std::string(ASRUtils::symbol_name(var->m_type_declaration)));
                }
            }
            // TODO: Uncomment the following line
            // ASR::ttype_t* var_type = ASRUtils::extract_type(ASRUtils::symbol_type(a.second));
            ASR::ttype_t* var_type = ASRUtils::type_get_past_pointer(ASRUtils::symbol_type(a.second));
            char* aggregate_type_name = nullptr;
            ASR::symbol_t* sym = nullptr;
            if( ASR::is_a<ASR::EnumType_t>(*var_type) ) {
                sym = ASR::down_cast<ASR::EnumType_t>(var_type)->m_enum_type;
                aggregate_type_name = ASRUtils::symbol_name(sym);
            }
            if( aggregate_type_name && ASRUtils::symbol_parent_symtab(sym) != current_symtab ) {
                struct_dependencies.push_back(std::string(aggregate_type_name));
                require(present(x.m_dependencies, x.n_dependencies, std::string(aggregate_type_name)),
                    std::string(x.m_name) + " depends on " + std::string(aggregate_type_name)
                    + " but it isn't found in its dependency list.");
            }
        }
        for( size_t i = 0; i < x.n_dependencies; i++ ) {
            require(std::find(struct_dependencies.begin(), struct_dependencies.end(),
                    std::string(x.m_dependencies[i])) != struct_dependencies.end(),
                std::string(x.m_dependencies[i]) + " is not a dependency of " + std::string(x.m_name)
                + " but it is present in its dependency list.");
        }

        verify_unique_dependencies(x.m_dependencies, x.n_dependencies,
                                   x.m_name, x.base.base.loc);
        current_symtab = parent_symtab;
    }

    // `class(*)`, and the assumed-type temporaries the array passes build
    // from it, resolve to a type that is polymorphic by construction.
    static bool declares_unlimited_polymorphic(ASR::Struct_t *s) {
        if (s->m_struct_signature == nullptr) return false;
        if (!ASR::is_a<ASR::StructType_t>(*s->m_struct_signature)) return false;
        return ASR::down_cast<ASR::StructType_t>(
            s->m_struct_signature)->m_is_unlimited_polymorphic;
    }

    // A final subroutine is called by the compiler, never by the program, so
    // there is no call site to check it against. It takes exactly one
    // argument, the entity being finalized, and returns nothing.
    void verify_final_procedures(const Struct_t &x) {
        if (!check_external || x.m_symtab->parent == nullptr) return;
        for (size_t i = 0; i < x.n_member_functions; i++) {
            ASR::symbol_t *sym =
                x.m_symtab->parent->resolve_symbol(x.m_member_functions[i]);
            if (sym == nullptr) continue;
            sym = ASRUtils::symbol_get_past_external(sym);
            if (sym == nullptr || !ASR::is_a<ASR::Function_t>(*sym)) continue;
            ASR::Function_t *final_proc = ASR::down_cast<ASR::Function_t>(sym);
            std::string which = "Final procedure '" +
                std::string(x.m_member_functions[i]) + "' of '" +
                std::string(x.m_name) + "'";
            require_id(final_proc->m_return_var == nullptr,
                "asr.verify.struct.final_procedure_signature",
                which + " must be a subroutine");
            require_id(final_proc->n_args == 1,
                "asr.verify.struct.final_procedure_signature",
                which + " must take exactly one argument, not " +
                std::to_string(final_proc->n_args));
        }
    }

    // A deferred binding promises that every concrete type in the hierarchy
    // supplies a body for it. A type that is not abstract and never overrides
    // one leaves the dispatch table with a hole nothing fills, which is a
    // call through a null slot rather than a diagnostic.
    void verify_deferred_bindings(const Struct_t &x) {
        if (!check_external || x.m_is_abstract) return;
        ASR::Struct_t *type = const_cast<ASR::Struct_t*>(&x);
        std::set<const ASR::Struct_t*> seen;
        const ASR::Struct_t *s = &x;
        while (s != nullptr) {
            if (!seen.insert(s).second) return;
            for (auto &item : s->m_symtab->get_scope()) {
                if (!ASR::is_a<ASR::StructMethodDeclaration_t>(*item.second)) {
                    continue;
                }
                ASR::StructMethodDeclaration_t *binding =
                    ASR::down_cast<ASR::StructMethodDeclaration_t>(
                        item.second);
                if (!binding->m_is_deferred) continue;
                // The binding in effect for `x` is the nearest one that is or
                // overrides this deferred binding; a binding that only shares
                // its name overrides nothing.
                ASR::StructMethodDeclaration_t *in_effect =
                    ASRUtils::type_bound_specific_binding(item.second, type);
                require_id(in_effect != nullptr && !in_effect->m_is_deferred,
                    "asr.verify.struct.deferred_binding_overridden",
                    "'" + std::string(x.m_name) + "' is not abstract but "
                    "does not override the deferred type bound procedure '" +
                    item.first + "'");
            }
            ASR::symbol_t *parent = s->m_parent == nullptr ? nullptr
                : ASRUtils::symbol_get_past_external(s->m_parent);
            s = (parent != nullptr && ASR::is_a<ASR::Struct_t>(*parent))
                ? ASR::down_cast<ASR::Struct_t>(parent) : nullptr;
        }
    }

    void verify_type_trait_obligations(const Struct_t &x) {
        require_id(!x.n_trait_obligations || x.m_trait_obligations,
            "asr.verify.struct.trait_obligations",
            "Type adoption must retain its nominal trait obligations");
        for (size_t i = 0; i < x.n_trait_obligations; i++) {
            require_id(x.m_trait_obligations[i] &&
                    symtab_in_scope(current_symtab, x.m_trait_obligations[i]),
                "asr.verify.struct.trait_obligation_in_scope",
                "An adopted trait must be visible in the type's declaring scope");
        }
        if (!check_external) return;
        std::set<symbol_t*> traits;
        for (size_t i = 0; i < x.n_trait_obligations; i++) {
            auto *trait = ASRUtils::symbol_get_past_external(x.m_trait_obligations[i]);
            require_id(trait && ASR::is_a<Trait_t>(*trait) &&
                    ASR::down_cast<Trait_t>(trait)->m_kind == trait_kindType::UniversalTrait &&
                    traits.insert(trait).second,
                "asr.verify.struct.trait_obligations",
                "Type obligations must identify distinct universal traits");
        }
        auto *parent = ASRUtils::symbol_get_past_external(x.m_parent);
        if (parent && ASR::is_a<Struct_t>(*parent)) {
            auto *structure = ASR::down_cast<Struct_t>(parent);
            for (size_t i = 0; i < structure->n_trait_obligations; i++) {
                require_id(traits.count(ASRUtils::symbol_get_past_external(
                        structure->m_trait_obligations[i])),
                    "asr.verify.struct.inherited_trait_obligations",
                    "A type must retain every nominal obligation of its parent");
            }
        }
        std::map<symbol_t*, TraitImplementation_t*> implementations;
        if (!traits.empty()) {
            for (const auto &entry : x.m_symtab->parent->get_scope()) {
                if (!ASR::is_a<TraitImplementation_t>(*entry.second)) continue;
                auto *implementation = ASR::down_cast<TraitImplementation_t>(entry.second);
                if (ASRUtils::symbol_get_past_external(implementation->m_type_declaration) ==
                        &x.base) {
                    implementations.emplace(ASRUtils::symbol_get_past_external(
                        implementation->m_trait), implementation);
                }
            }
        }
        std::map<std::string, std::vector<Function_t*>> methods;
        for (auto *trait : traits) {
            auto hierarchy = verify_trait_hierarchy(
                *ASR::down_cast<Trait_t>(trait), x.base.base.loc);
            auto proof = implementations.find(trait);
            require_id(x.m_is_abstract || proof != implementations.end(),
                "asr.verify.struct.concrete_trait_obligations",
                "A concrete type must provide complete evidence for every adopted trait");
            for (auto *member : hierarchy.members) {
                // An initializer or operator requirement has no receiver and is
                // bound by signature, not by a type-bound name; the conformance
                // that proves the obligation binds each of them.
                if (ASRUtils::trait_member_operation(member)) continue;
                auto *required = ASRUtils::trait_method_function(member);
                std::string message = ASRUtils::trait_message_name(member);
                auto &known = methods[message];
                for (auto *previous : known) {
                    require_id(ASRUtils::trait_messages_combine(*previous, *required),
                        "asr.verify.struct.compatible_trait_obligations",
                        "Adopted traits must agree on shared method signatures");
                }
                known.push_back(required);
                symbol_t *method = nullptr;
                std::set<const Struct_t*> seen;
                for (const Struct_t *s = &x; s && !method && seen.insert(s).second;) {
                    method = s->m_symtab->get_symbol(message);
                    auto *base = ASRUtils::symbol_get_past_external(s->m_parent);
                    s = base && ASR::is_a<Struct_t>(*base)
                        ? ASR::down_cast<Struct_t>(base) : nullptr;
                }
                auto *declaration = method && ASR::is_a<StructMethodDeclaration_t>(*method)
                    ? ASR::down_cast<StructMethodDeclaration_t>(method) : nullptr;
                // A generic binding of the message's name implements it with
                // the specific that the conformance binds.
                auto *bound = proof != implementations.end()
                    ? ASRUtils::find_trait_binding(*proof->second, member) : nullptr;
                if (method && bound && ASR::is_a<GenericProcedure_t>(*method)) {
                    auto *generic = ASR::down_cast<GenericProcedure_t>(method);
                    for (size_t j = 0; j < generic->n_procs; j++) {
                        auto *specific = ASRUtils::symbol_get_past_external(generic->m_procs[j]);
                        if (ASR::is_a<StructMethodDeclaration_t>(*specific) &&
                                ASRUtils::symbol_get_past_external(
                                    ASR::down_cast<StructMethodDeclaration_t>(specific)->m_proc) ==
                                ASRUtils::symbol_get_past_external(bound->m_procedure)) {
                            declaration = ASR::down_cast<StructMethodDeclaration_t>(specific);
                        }
                    }
                }
                if (!declaration || declaration->m_is_deferred) {
                    require_id(x.m_is_abstract && proof == implementations.end(),
                        "asr.verify.struct.trait_method_implemented",
                        "A type adoption must use a concrete ordinary binding for each method");
                    continue;
                }
                auto *procedure = verify_runtime_trait_procedure(declaration->m_proc,
                    declaration->base.base.loc, "asr.verify.struct.trait_method_procedure");
                trait_binding_t binding;
                binding.loc = declaration->base.base.loc;
                binding.m_member = member;
                binding.m_procedure = declaration->m_proc;
                binding.m_is_nopass = declaration->m_is_nopass;
                size_t self = ASRUtils::passed_object_index(*declaration, procedure);
                binding.m_self_argument = self < procedure->n_args
                    ? ASRUtils::EXPR2VAR(procedure->m_args[self])->m_name : nullptr;
                verify_trait_binding(const_cast<symbol_t*>(&x.base), binding, false);
                if (proof != implementations.end()) {
                    require_id(bound && ASRUtils::trait_bindings_equal(*bound, binding),
                        "asr.verify.struct.trait_method_binding",
                        "Nominal conformance must use the effective ordinary type-bound procedure");
                }
            }
        }
    }

    // The definition of a generic derived type is the symbol of its
    // package's name and records the package's binders in order; the
    // package belongs to a module.
    void verify_generic_type_definition(const Struct_t &x,
            const GenericTypeDefinition_t &definition) {
        ASR::symbol_t *owner = ASRUtils::get_asr_owner(&x.base);
        auto *package = owner && ASR::is_a<Template_t>(*owner)
            ? ASR::down_cast<Template_t>(owner) : nullptr;
        ASR::symbol_t *unit = package ? ASRUtils::get_asr_owner(owner) : nullptr;
        require_id(package && std::string(package->m_name) == x.m_name &&
                package->m_symtab->get_symbol(package->m_name) == &x.base &&
                unit && ASR::is_a<Module_t>(*unit),
            "asr.verify.generic_type.definition_owner",
            "A generic type's definition must be the symbol of its package's name "
            "in a module");
        if (!package) return;
        bool binders = definition.n_parameters == package->n_args;
        for (size_t i = 0; binders && i < definition.n_parameters; i++) {
            ASR::symbol_t *binder = package->m_symtab->get_symbol(package->m_args[i]);
            binders = binder && definition.m_parameters[i] == binder &&
                ASR::is_a<Variable_t>(*binder) &&
                ASR::is_a<TypeParameter_t>(*ASR::down_cast<Variable_t>(binder)->m_type);
        }
        require_id(binders, "asr.verify.generic_type.definition_owner",
            "A generic type's definition must record its package's binders in order");
    }

    // The universal-trait constraints of the binder `binder` of a package,
    // in constraint order.
    static std::vector<TraitConstraint_t*> universal_constraints(const Template_t &package,
            ASR::symbol_t *binder) {
        std::vector<TraitConstraint_t*> constraints;
        for (const auto &entry : package.m_symtab->get_scope()) {
            if (!ASR::is_a<TraitConstraint_t>(*entry.second)) continue;
            auto *constraint = ASR::down_cast<TraitConstraint_t>(entry.second);
            auto *trait = ASRUtils::symbol_get_past_external(constraint->m_trait);
            if (ASRUtils::symbol_get_past_external(constraint->m_parameter) == binder &&
                    trait && ASR::is_a<Trait_t>(*trait) &&
                    ASR::down_cast<Trait_t>(trait)->m_kind ==
                        trait_kindType::UniversalTrait) {
                constraints.push_back(constraint);
            }
        }
        return constraints;
    }

    // `concrete` instantiates the generic type that `symbolic` instantiates,
    // with each type parameter replaced by the type argument of that name on
    // the enclosing instance `metadata`. Evidence is not compared: a symbolic
    // argument carries none, and a concrete argument records its own.
    static bool symbolic_component_instance(const Template_t &package,
            const Struct_t &enclosing_definition,
            const GenericTypeInstance_t &metadata,
            const Struct_t &enclosing_instance,
            const Struct_t &symbolic,
            const Struct_t &concrete) {
        if (ASRUtils::is_symbolic_generic_instance(concrete)) return false;
        auto *symbolic_meta = ASRUtils::generic_type_instance(symbolic);
        auto *concrete_meta = ASRUtils::generic_type_instance(concrete);
        if (!symbolic_meta || !concrete_meta ||
                symbolic_meta->n_arguments != concrete_meta->n_arguments ||
                ASRUtils::generic_instance_definition(*symbolic_meta) !=
                    ASRUtils::generic_instance_definition(*concrete_meta)) {
            return false;
        }
        for (size_t i = 0; i < symbolic_meta->n_arguments; i++) {
            const auto &symbolic_argument = symbolic_meta->m_arguments[i];
            const auto &concrete_argument = concrete_meta->m_arguments[i];
            if (symbolic_argument.m_type &&
                    ASR::is_a<TypeParameter_t>(*symbolic_argument.m_type)) {
                std::string parameter = ASR::down_cast<TypeParameter_t>(
                    symbolic_argument.m_type)->m_param;
                bool found = false;
                for (size_t j = 0; j < package.n_args && j < metadata.n_arguments; j++) {
                    if (parameter != package.m_args[j]) continue;
                    found = true;
                    if (!ASRUtils::trait_type_argument_equal(
                            {concrete_argument.m_type,
                                concrete_argument.m_type_declaration},
                            {metadata.m_arguments[j].m_type,
                                metadata.m_arguments[j].m_type_declaration})) {
                        return false;
                    }
                }
                if (!found) return false;
            } else {
                ASR::symbol_t *sym_decl = symbolic_argument.m_type_declaration
                    ? ASRUtils::symbol_get_past_external(symbolic_argument.m_type_declaration)
                    : nullptr;
                ASR::symbol_t *conc_decl = concrete_argument.m_type_declaration
                    ? ASRUtils::symbol_get_past_external(concrete_argument.m_type_declaration)
                    : nullptr;
                if (sym_decl && ASR::is_a<Struct_t>(*sym_decl) &&
                        ASRUtils::is_symbolic_generic_instance(*ASR::down_cast<Struct_t>(sym_decl))) {
                    if (!conc_decl || !ASR::is_a<Struct_t>(*conc_decl) ||
                            !symbolic_component_instance(package, enclosing_definition,
                                metadata, enclosing_instance,
                                *ASR::down_cast<Struct_t>(sym_decl),
                                *ASR::down_cast<Struct_t>(conc_decl))) {
                        return false;
                    }
                } else if (sym_decl && sym_decl == &enclosing_definition.base) {
                    if (conc_decl != &enclosing_instance.base) return false;
                } else if (!ASRUtils::trait_type_argument_equal(
                        {symbolic_argument.m_type, symbolic_argument.m_type_declaration},
                        {concrete_argument.m_type,
                            concrete_argument.m_type_declaration})) {
                    return false;
                }
            }
        }
        return true;
    }

    // Whether the type `instance` of an instance's component (declared by
    // `instance_declaration`) is the type `definition` of the definition's
    // component (declared by `definition_declaration`) with each parameter
    // replaced by its type argument and the definition by the instance.
    // A component that is a symbolic generic instance (Entry{U} inside
    // Vector{U}) matches the concrete instance of those arguments.
    // Procedure types are compared by kind only.
    static bool instance_component_type(const Template_t &package,
            const Struct_t &definition_struct, const GenericTypeInstance_t &metadata,
            const Struct_t &x, ASR::ttype_t *definition,
            ASR::symbol_t *definition_declaration, ASR::ttype_t *instance,
            ASR::symbol_t *instance_declaration) {
        while (definition && instance && definition->type == instance->type) {
            if (ASR::is_a<Allocatable_t>(*definition)) {
                definition = ASR::down_cast<Allocatable_t>(definition)->m_type;
                instance = ASR::down_cast<Allocatable_t>(instance)->m_type;
            } else if (ASR::is_a<Pointer_t>(*definition)) {
                definition = ASR::down_cast<Pointer_t>(definition)->m_type;
                instance = ASR::down_cast<Pointer_t>(instance)->m_type;
            } else if (ASR::is_a<Array_t>(*definition)) {
                if (ASR::down_cast<Array_t>(definition)->n_dims !=
                        ASR::down_cast<Array_t>(instance)->n_dims) return false;
                definition = ASR::down_cast<Array_t>(definition)->m_type;
                instance = ASR::down_cast<Array_t>(instance)->m_type;
            } else {
                break;
            }
        }
        if (!definition || !instance) return false;
        if (ASR::is_a<TypeParameter_t>(*definition)) {
            std::string parameter = ASR::down_cast<TypeParameter_t>(definition)->m_param;
            for (size_t i = 0; i < package.n_args && i < metadata.n_arguments; i++) {
                if (parameter != package.m_args[i]) continue;
                const auto &argument = metadata.m_arguments[i];
                if (argument.m_type && ASR::is_a<TraitObjectType_t>(*argument.m_type)) {
                    ASR::ttype_t *inst_inner = ASR::is_a<Allocatable_t>(*instance)
                        ? ASR::down_cast<Allocatable_t>(instance)->m_type : instance;
                    return ASR::is_a<TraitObjectType_t>(*inst_inner) &&
                        !ASRUtils::trait_object_binder(inst_inner) &&
                        ASRUtils::trait_runtime_contract(inst_inner) ==
                            ASRUtils::trait_runtime_contract(argument.m_type);
                }
                if (argument.m_type_declaration) {
                    return ASR::is_a<StructType_t>(*instance) && !ASRUtils::is_class_type(
                            instance) && instance_declaration &&
                        ASRUtils::symbol_get_past_external(instance_declaration) ==
                            ASRUtils::symbol_get_past_external(argument.m_type_declaration);
                }
                if (ASRUtils::is_existential_string(argument.m_type)) {
                    int expected_kind = ASR::down_cast<ASR::String_t>(
                        ASRUtils::extract_type(argument.m_type))->m_kind;
                    if (ASR::is_a<Allocatable_t>(*instance)) {
                        ASR::ttype_t *inner = ASR::down_cast<Allocatable_t>(instance)->m_type;
                        if (ASR::is_a<String_t>(*inner)) {
                            auto *s = ASR::down_cast<String_t>(inner);
                            return s->m_kind == expected_kind &&
                                s->m_len_kind == ASR::string_length_kindType::DeferredLength;
                        }
                    }
                    if (ASR::is_a<StructType_t>(*instance) && !ASRUtils::is_class_type(instance) &&
                            instance_declaration) {
                        ASR::symbol_t *decl = ASRUtils::symbol_get_past_external(instance_declaration);
                        if (decl && ASR::is_a<Struct_t>(*decl)) {
                            auto *st = ASR::down_cast<Struct_t>(decl);
                            bool in_tu_root = st->m_symtab && st->m_symtab->parent &&
                                st->m_symtab->parent->parent == nullptr;
                            if (in_tu_root && st->n_members == 1 &&
                                    std::string(st->m_name).rfind("__existential_string_k", 0) == 0 &&
                                    std::string(st->m_members[0]) == "value") {
                                ASR::symbol_t *mem = st->m_symtab->get_symbol("value");
                                if (mem && ASR::is_a<Variable_t>(*mem)) {
                                    ASR::ttype_t *mt = ASR::down_cast<Variable_t>(mem)->m_type;
                                    if (ASR::is_a<Allocatable_t>(*mt)) {
                                        ASR::ttype_t *inner = ASR::down_cast<Allocatable_t>(mt)->m_type;
                                        if (ASR::is_a<String_t>(*inner)) {
                                            auto *s = ASR::down_cast<String_t>(inner);
                                            return s->m_kind == expected_kind &&
                                                s->m_len_kind == ASR::string_length_kindType::DeferredLength;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                return ASRUtils::types_equal(instance, argument.m_type, nullptr, nullptr);
            }
            return false;
        }
        if (definition->type != instance->type) return false;
        if (auto *binder = ASRUtils::trait_object_binder(definition)) {
            // class(P) of a trait parameter: a trait object of its argument.
            for (size_t i = 0; i < package.n_args && i < metadata.n_arguments; i++) {
                if (std::string(ASRUtils::symbol_name(binder)) != package.m_args[i]) continue;
                return !ASRUtils::trait_object_binder(instance) &&
                    ASRUtils::trait_runtime_contract(instance) ==
                        ASRUtils::trait_runtime_contract(metadata.m_arguments[i].m_type);
            }
            return false;
        }
        if (ASR::is_a<StructType_t>(*definition)) {
            ASR::symbol_t *original = definition_declaration
                ? ASRUtils::symbol_get_past_external(definition_declaration) : nullptr;
            ASR::symbol_t *copy = instance_declaration
                ? ASRUtils::symbol_get_past_external(instance_declaration) : nullptr;
            if (!copy || ASRUtils::is_class_type(definition) !=
                    ASRUtils::is_class_type(instance)) return false;
            if (original && ASR::is_a<Struct_t>(*original) &&
                    ASRUtils::is_symbolic_generic_instance(
                        *ASR::down_cast<Struct_t>(original))) {
                return ASR::is_a<Struct_t>(*copy) && symbolic_component_instance(
                    package, definition_struct, metadata, x,
                    *ASR::down_cast<Struct_t>(original),
                    *ASR::down_cast<Struct_t>(copy));
            }
            return original == &definition_struct.base ? copy == &x.base : copy == original;
        }
        if (ASR::is_a<FunctionType_t>(*definition)) return true;
        return ASRUtils::types_equal(definition, instance, nullptr, nullptr);
    }

    // An instance of a generic derived type is an ordinary type of a module
    // or program. It records the definition it instantiates, for each
    // parameter a concrete type argument with the conformance selected for
    // each universal-trait constraint of the parameter, and the copies of the
    // package's procedures its owner owns for it. Its components are the
    // definition's with the arguments substituted; once completed, its
    // obligations, bindings and procedure copies are the definition's. Its
    // metadata references are visible from its own scope.
    void verify_generic_type_instance(const Struct_t &x,
            const GenericTypeInstance_t &instance) {
        SymbolTable *owner_scope = x.m_symtab->parent;
        ASR::symbol_t *unit = owner_scope && owner_scope->asr_owner &&
                ASR::is_a<ASR::symbol_t>(*owner_scope->asr_owner)
            ? ASR::down_cast<ASR::symbol_t>(owner_scope->asr_owner) : nullptr;
        require_id(unit && (ASR::is_a<Module_t>(*unit) || ASR::is_a<Program_t>(*unit)),
            "asr.verify.generic_type.instance_owner",
            "A generic type's instance must be declared in a module or program");
        require_id(instance.m_definition &&
                symtab_in_scope(x.m_symtab, instance.m_definition),
            "asr.verify.generic_type.instance_definition",
            "A generic type's instance must reference a visible definition");
        if (!check_external || !instance.m_definition || !owner_scope) return;
        ASR::symbol_t *definition_symbol =
            ASRUtils::symbol_get_past_external(instance.m_definition);
        auto *definition = definition_symbol && ASR::is_a<Struct_t>(*definition_symbol)
            ? ASR::down_cast<Struct_t>(definition_symbol) : nullptr;
        ASR::symbol_t *owner = definition ? ASRUtils::get_asr_owner(definition_symbol) : nullptr;
        auto *package = owner ? ASRUtils::generic_type_package(owner) : nullptr;
        require_id(definition && package &&
                ASRUtils::generic_type_definition(*package) == definition &&
                instance.n_arguments == package->n_args,
            "asr.verify.generic_type.instance_definition",
            "A generic type's instance must instantiate a generic type's definition "
            "with one type argument per parameter");
        if (!definition || !package || instance.n_arguments != package->n_args) return;
        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> types;
        for (size_t i = 0; i < instance.n_arguments; i++) {
            types[package->m_args[i]] = {instance.m_arguments[i].m_type,
                instance.m_arguments[i].m_type_declaration};
        }
        for (size_t i = 0; i < instance.n_arguments; i++) {
            const auto &argument = instance.m_arguments[i];
            ASR::ttype_t *type = argument.m_type;
            bool structure = type && ASR::is_a<StructType_t>(*type);
            ASR::symbol_t *declaration = argument.m_type_declaration
                ? ASRUtils::symbol_get_past_external(argument.m_type_declaration) : nullptr;
            if (ASRUtils::trait_parameter_binder(
                    package->m_symtab->get_symbol(package->m_args[i]))) {
                // An erased trait parameter carries its descriptor in a hidden
                // component of the generic type instance.
                if (type && ASR::is_a<TraitDescriptorType_t>(*type)) {
                    require_id(!argument.m_type_declaration && argument.n_evidence == 0,
                        "asr.verify.generic_type.instance_arguments",
                        "An erased trait parameter argument of a generic type must not "
                        "have a concrete declaration or evidence");
                    continue;
                }
                // The argument of a trait parameter (E1) is a visible trait,
                // and its type the trait object of the trait's contract.
                require_id(type && ASR::is_a<TraitObjectType_t>(*type) &&
                        !ASRUtils::trait_object_binder(type) && declaration &&
                        ASR::is_a<Trait_t>(*declaration) &&
                        symtab_in_scope(x.m_symtab, argument.m_type_declaration) &&
                        argument.n_evidence == 0 &&
                        ASRUtils::trait_runtime_contract(type) ==
                            ASRUtils::trait_runtime_contract(argument.m_type_declaration),
                    "asr.verify.generic_type.instance_arguments",
                    "The argument of a trait parameter of a generic type must be a visible "
                    "trait, of the type of its trait objects");
                continue;
            }
            bool trait_obj = type && ASR::is_a<TraitObjectType_t>(*type) &&
                !ASRUtils::trait_object_binder(type);
            require_id(type && !ASRUtils::is_array(type) && !ASRUtils::is_pointer(type) &&
                    !ASRUtils::is_allocatable(type) &&
                    !ASR::is_a<TypeParameter_t>(*type) &&
                    (structure ? argument.m_type_declaration &&
                        symtab_in_scope(x.m_symtab, argument.m_type_declaration) &&
                        declaration && ASR::is_a<Struct_t>(*declaration) &&
                        (!ASRUtils::is_class_type(type) ||
                            ASRUtils::is_unlimited_polymorphic_type(type))
                    : trait_obj ? argument.m_type_declaration &&
                        symtab_in_scope(x.m_symtab, argument.m_type_declaration) &&
                        declaration && ASR::is_a<TraitRuntimeContract_t>(*declaration) &&
                        ASRUtils::trait_runtime_contract(type) ==
                            ASR::down_cast<TraitRuntimeContract_t>(declaration)
                    : !argument.m_type_declaration && (type_set_concrete_kind(type) ||
                        constant_length_character(type) ||
                        ASRUtils::is_existential_string(type))),
                "asr.verify.generic_type.instance_arguments",
                "A generic type argument must be a concrete scalar intrinsic type, "
                "character of a constant length included, a visible nonpolymorphic "
                "derived type, or an existential trait type");
            ASR::symbol_t *binder = package->m_symtab->get_symbol(package->m_args[i]);
            auto constraints = universal_constraints(*package, binder);
            if (argument.n_evidence == 0 && !constraints.empty()) {
                // Only an instance its owner has not completed yet has no
                // conformances to select.
                auto *pending = declaration && ASR::is_a<Struct_t>(*declaration)
                    ? ASR::down_cast<Struct_t>(declaration) : nullptr;
                require_id(pending && ASRUtils::generic_type_instance(*pending) &&
                        pending->m_symtab->parent == owner_scope &&
                        pending->n_trait_obligations == 0,
                    "asr.verify.generic_type.instance_evidence",
                    "A generic type argument must record the conformance selected for "
                    "each universal-trait constraint of its parameter");
                continue;
            }
            require_id(argument.n_evidence == constraints.size(),
                "asr.verify.generic_type.instance_evidence",
                "A generic type argument must record one conformance per universal-trait "
                "constraint of its parameter");
            for (size_t j = 0; j < argument.n_evidence && j < constraints.size(); j++) {
                ASR::symbol_t *evidence = argument.m_evidence[j]
                    ? ASRUtils::symbol_get_past_external(argument.m_evidence[j]) : nullptr;
                auto *implementation = evidence && ASR::is_a<TraitImplementation_t>(*evidence)
                    ? ASR::down_cast<TraitImplementation_t>(evidence) : nullptr;
                bool provides = false;
                auto *trait = implementation
                    ? ASRUtils::symbol_get_past_external(implementation->m_trait) : nullptr;
                if (trait && ASR::is_a<Trait_t>(*trait)) {
                    auto hierarchy = verify_trait_hierarchy(*ASR::down_cast<Trait_t>(trait),
                        x.base.base.loc);
                    for (auto *provided : hierarchy.traits) {
                        provides |= &provided->base == ASRUtils::symbol_get_past_external(
                            constraints[j]->m_trait);
                    }
                }
                require_id(implementation && provides &&
                        symtab_in_scope(x.m_symtab, argument.m_evidence[j]) &&
                        ASRUtils::trait_implementation_matches_type(*implementation,
                            declaration, type),
                    "asr.verify.generic_type.instance_evidence",
                    "A generic type argument's evidence must be a visible conformance of "
                    "the argument to its constraint's trait");
                if (!implementation) continue;
                auto associated = constraints[j]->n_same_types
                    ? ASRUtils::trait_implementation_associated_types(*implementation)
                    : ASRUtils::TraitAssociatedTypes{};
                for (size_t k = 0; k < constraints[j]->n_same_types; k++) {
                    const auto &bound = constraints[j]->m_same_types[k];
                    auto *declaration = ASRUtils::symbol_get_past_external(bound.m_associated_type);
                    auto expected = ASRUtils::substitute_trait_type_argument(
                        {bound.m_type, bound.m_type_declaration}, types,
                        definition_symbol, const_cast<ASR::symbol_t*>(&x.base));
                    require_id(associated.count(declaration) &&
                            ASRUtils::trait_type_argument_equal(expected, associated.at(declaration)),
                        "asr.verify.generic_type.same_type_evidence",
                        "An instance's selected conformance must satisfy its associated equalities");
                }
                // Each binding implements its message's receiver intent
                // exactly (verified with the conformance), which the
                // generic's calls were checked against.
                for (size_t k = 0; k < constraints[j]->n_requirements; k++) {
                    auto *binding = ASRUtils::find_trait_binding(*implementation,
                        constraints[j]->m_requirements[k].m_member);
                    require_id(!binding || ASRUtils::trait_binding_receiver_intent(*binding) ==
                            ASRUtils::trait_member_receiver_intent(binding->m_member),
                        "asr.verify.generic_type.receiver_evidence",
                        "A constraint's evidence must bind each message to a procedure whose "
                        "receiver has the message's receiver intent");
                }
            }
        }
        size_t n_erased_descriptors = 0;
        for (size_t i = 0; i < instance.n_arguments; i++) {
            if (instance.m_arguments[i].m_type &&
                    ASR::is_a<TraitDescriptorType_t>(*instance.m_arguments[i].m_type)) {
                n_erased_descriptors++;
            }
        }
        bool members = x.n_members == definition->n_members + n_erased_descriptors;
        for (size_t i = 0; members && i < definition->n_members; i++) {
            ASR::symbol_t *copy = x.m_symtab->get_symbol(x.m_members[i]);
            ASR::symbol_t *original = definition->m_symtab->get_symbol(definition->m_members[i]);
            members = std::string(x.m_members[i]) == definition->m_members[i] &&
                copy && ASR::is_a<Variable_t>(*copy) && original &&
                ASR::is_a<Variable_t>(*original) && instance_component_type(*package,
                    *definition, instance, x, ASR::down_cast<Variable_t>(original)->m_type,
                    ASR::down_cast<Variable_t>(original)->m_type_declaration,
                    ASR::down_cast<Variable_t>(copy)->m_type,
                    ASR::down_cast<Variable_t>(copy)->m_type_declaration);
            if (copy && ASR::is_a<Variable_t>(*copy)) {
                auto *component = ASR::down_cast<Variable_t>(copy);
                ConcreteInitializer initializer;
                for (auto *value : {component->m_symbolic_value, component->m_value}) {
                    if (value) initializer.visit_expr(*value);
                }
                require_id(initializer.concrete,
                    "asr.verify.generic_type.instance_initializer",
                    "A generic type instance's component initializer must not "
                    "contain deferred types");
            }
        }
        for (size_t i = definition->n_members; members && i < x.n_members; i++) {
            ASR::symbol_t *copy = x.m_symtab->get_symbol(x.m_members[i]);
            members = copy && ASRUtils::trait_descriptor_variable(copy) != nullptr;
        }
        bool obligations = x.n_trait_obligations == 0 ||
            x.n_trait_obligations == definition->n_trait_obligations;
        for (size_t i = 0; obligations && x.n_trait_obligations && i < x.n_trait_obligations; i++) {
            obligations = ASRUtils::symbol_get_past_external(x.m_trait_obligations[i]) ==
                ASRUtils::symbol_get_past_external(definition->m_trait_obligations[i]);
        }
        // An instance its owner has not completed yet has no bindings and no
        // procedure copies.
        // Collect conditional bindings and procedures from GenericTypeExtensions.
        std::set<std::string> extension_binding_names;
        size_t extension_procedures = 0;
        for (const auto &entry : package->m_symtab->get_scope()) {
            if (!ASR::is_a<GenericTypeExtension_t>(*entry.second)) continue;
            auto *ext = ASR::down_cast<GenericTypeExtension_t>(entry.second);
            for (size_t i = 0; i < ext->n_bindings; i++) {
                extension_binding_names.insert(ext->m_bindings[i].m_name);
            }
            std::set<ASR::symbol_t*> ext_reqs;
            for (const auto &ext_entry : ext->m_symtab->get_scope()) {
                if (!ASR::is_a<TraitConstraint_t>(*ext_entry.second)) continue;
                auto *c = ASR::down_cast<TraitConstraint_t>(ext_entry.second);
                for (size_t i = 0; i < c->n_requirements; i++) {
                    ext_reqs.insert(ASRUtils::symbol_get_past_external(
                        c->m_requirements[i].m_procedure));
                }
                for (size_t i = 0; i < c->n_intrinsic_requirements; i++) {
                    ext_reqs.insert(c->m_intrinsic_requirements[i].m_procedure);
                    for (size_t j = 0; j < c->m_intrinsic_requirements[i].n_witnesses; j++) {
                        ext_reqs.insert(c->m_intrinsic_requirements[i].m_witnesses[j].m_procedure);
                    }
                }
            }
            for (const auto &ext_entry : ext->m_symtab->get_scope()) {
                if ((ASR::is_a<Function_t>(*ext_entry.second) ||
                        ASR::is_a<Template_t>(*ext_entry.second)) &&
                        !ext_reqs.count(ext_entry.second)) {
                    extension_procedures++;
                }
            }
        }
        size_t bindings = 0, definition_bindings = 0;
        bool corresponding = true;
        for (const auto &entry : x.m_symtab->get_scope()) {
            // A member slot binds a member entry of a copy, not a copy.
            if (!ASR::is_a<StructMethodDeclaration_t>(*entry.second) ||
                    entry.first == intent_out_reset_binding_name ||
                    ASRUtils::dispatch_slot(
                        *ASR::down_cast<StructMethodDeclaration_t>(entry.second))) continue;
            bindings++;
            ASR::symbol_t *original = definition->m_symtab->get_symbol(entry.first);
            bool in_def = original && ASR::is_a<StructMethodDeclaration_t>(*original);
            bool in_ext = extension_binding_names.count(entry.first) > 0;
            corresponding &= (in_def || in_ext);
        }
        for (const auto &entry : definition->m_symtab->get_scope()) {
            if (ASR::is_a<StructMethodDeclaration_t>(*entry.second)) definition_bindings++;
        }
        bool complete = bindings || x.n_trait_obligations || instance.n_procedures;
        require_id(members && obligations && corresponding &&
                (!complete || (bindings >= definition_bindings &&
                    bindings <= definition_bindings + extension_binding_names.size() &&
                    x.n_trait_obligations == definition->n_trait_obligations)),
            "asr.verify.generic_type.instance_layout",
            "A generic type's instance must have its definition's components, with "
            "its type arguments substituted, obligations and bindings");
        // The procedures of the package that are not requirements of its
        // constraints are copied, once each, into the owner of a completed
        // instance; its bindings and conformances use those copies.
        std::set<ASR::symbol_t*> requirements;
        size_t package_procedures = 0;
        for (const auto &entry : package->m_symtab->get_scope()) {
            if (!ASR::is_a<TraitConstraint_t>(*entry.second)) continue;
            auto *constraint = ASR::down_cast<TraitConstraint_t>(entry.second);
            for (size_t i = 0; i < constraint->n_requirements; i++) {
                requirements.insert(ASRUtils::symbol_get_past_external(
                    constraint->m_requirements[i].m_procedure));
            }
            for (size_t i = 0; i < constraint->n_intrinsic_requirements; i++) {
                const auto &requirement = constraint->m_intrinsic_requirements[i];
                requirements.insert(requirement.m_procedure);
                for (size_t j = 0; j < requirement.n_witnesses; j++) {
                    requirements.insert(requirement.m_witnesses[j].m_procedure);
                }
            }
        }
        for (const auto &entry : package->m_symtab->get_scope()) {
            if ((ASR::is_a<Function_t>(*entry.second) || ASR::is_a<Template_t>(*entry.second)) &&
                    !requirements.count(entry.second)) package_procedures++;
        }
        bool procedures = !complete ||
            (instance.n_procedures >= package_procedures &&
             instance.n_procedures <= package_procedures + extension_procedures);
        std::set<ASR::symbol_t*> copies;
        for (size_t i = 0; procedures && i < instance.n_procedures; i++) {
            ASR::symbol_t *copy = instance.m_procedures[i];
            procedures = copy && !ASR::is_a<ExternalSymbol_t>(*copy) &&
                ASRUtils::symbol_parent_symtab(copy) == owner_scope &&
                (ASR::is_a<Function_t>(*copy) || (ASR::is_a<Template_t>(*copy) &&
                    ASRUtils::trait_method_function(copy))) &&
                copies.insert(copy).second;
        }
        for (const auto &entry : x.m_symtab->get_scope()) {
            if (!procedures || !ASR::is_a<StructMethodDeclaration_t>(*entry.second) ||
                    entry.first == intent_out_reset_binding_name ||
                    ASRUtils::dispatch_slot(
                        *ASR::down_cast<StructMethodDeclaration_t>(entry.second))) continue;
            procedures = ASRUtils::generic_instance_procedure(instance,
                ASR::down_cast<StructMethodDeclaration_t>(entry.second)->m_proc);
        }
        // A conformance binds an inherited procedure through the copy of
        // the parent instance that owns it.
        auto inherited_copy = [&](ASR::symbol_t *procedure) {
            std::set<const Struct_t*> seen;
            for (const Struct_t *type = &x; type && seen.insert(type).second;
                    type = type->m_parent && ASR::is_a<Struct_t>(
                        *ASRUtils::symbol_get_past_external(type->m_parent))
                        ? ASR::down_cast<Struct_t>(
                            ASRUtils::symbol_get_past_external(type->m_parent))
                        : nullptr) {
                auto *metadata = ASRUtils::generic_type_instance(*type);
                if (metadata && ASRUtils::generic_instance_procedure(*metadata, procedure)) {
                    return true;
                }
            }
            return false;
        };
        for (const auto &entry : owner_scope->get_scope()) {
            if (!procedures || !ASR::is_a<TraitImplementation_t>(*entry.second)) continue;
            auto *conformance = ASR::down_cast<TraitImplementation_t>(entry.second);
            if (!conformance->m_type_declaration || ASRUtils::symbol_get_past_external(
                    conformance->m_type_declaration) != &x.base) continue;
            for (size_t i = 0; procedures && i < conformance->n_bindings; i++) {
                procedures = inherited_copy(conformance->m_bindings[i].m_procedure);
            }
        }
        require_id(procedures, "asr.verify.generic_type.instance_procedures",
            "A completed generic type's instance must record one copy, owned by its "
            "module or program, of each procedure of the package, and its bindings and "
            "conformances must use those copies or those of its parent instances");
        for (const auto &entry : owner_scope->get_scope()) {
            if (entry.second == &x.base || !ASR::is_a<Struct_t>(*entry.second)) continue;
            auto *other = ASR::down_cast<Struct_t>(entry.second);
            auto *metadata = ASRUtils::generic_type_instance(*other);
            if (!metadata || !metadata->m_definition ||
                    ASRUtils::symbol_get_past_external(metadata->m_definition) !=
                        definition_symbol ||
                    metadata->n_arguments != instance.n_arguments) continue;
            require_id(!ASRUtils::same_generic_instance(x, *other),
                "asr.verify.generic_type.instance_unique",
                "A scope must not declare two equal instances of a generic type");
        }
    }

    // A generic type extends only a generic type (TD-45): a definition the
    // parent's definition, with one type argument per parameter of the
    // parent, each a parameter of the definition or a concrete type; an
    // instance the parent's instance for those arguments, in which its own
    // arguments replace the parameters.
    bool generic_type_extends(const Struct_t &x) {
        auto *parent_symbol = ASRUtils::symbol_get_past_external(x.m_parent);
        if (!parent_symbol || !ASR::is_a<Struct_t>(*parent_symbol)) return false;
        auto *parent = ASR::down_cast<Struct_t>(parent_symbol);
        if (!parent->m_generic || parent->m_generic->type != x.m_generic->type) return false;
        if (ASR::is_a<GenericTypeDefinition_t>(*x.m_generic)) {
            auto *metadata = ASR::down_cast<GenericTypeDefinition_t>(x.m_generic);
            auto *package = ASRUtils::generic_type_package(ASRUtils::get_asr_owner(
                const_cast<ASR::symbol_t*>(&x.base)));
            auto *parent_package = ASRUtils::generic_type_package(
                ASRUtils::get_asr_owner(parent_symbol));
            if (!package || !parent_package ||
                    metadata->n_parent_arguments != parent_package->n_args) return false;
            for (size_t i = 0; i < metadata->n_parent_arguments; i++) {
                const auto &argument = metadata->m_parent_arguments[i];
                if (!argument.m_type || argument.n_evidence) return false;
                if (!ASR::is_a<TypeParameter_t>(*argument.m_type)) {
                    // A concrete argument names its derived type.
                    if (ASR::is_a<StructType_t>(*argument.m_type) !=
                            (argument.m_type_declaration != nullptr)) return false;
                    continue;
                }
                // A binder of the definition.
                std::string binder = ASR::down_cast<TypeParameter_t>(argument.m_type)->m_param;
                bool binds = false;
                for (size_t j = 0; j < package->n_args; j++) {
                    binds = binds || binder == package->m_args[j];
                }
                if (!binds || argument.m_type_declaration) return false;
            }
            return true;
        }
        auto *instance = ASR::down_cast<GenericTypeInstance_t>(x.m_generic);
        auto *parent_instance = ASR::down_cast<GenericTypeInstance_t>(parent->m_generic);
        auto *definition = ASRUtils::generic_instance_definition(*instance);
        auto *metadata = ASRUtils::generic_type_definition_metadata(*definition);
        auto *package = ASRUtils::generic_type_package(ASRUtils::get_asr_owner(
            &definition->base));
        if (!metadata || !package || !definition->m_parent ||
                ASRUtils::symbol_get_past_external(definition->m_parent) !=
                    &ASRUtils::generic_instance_definition(*parent_instance)->base ||
                metadata->n_parent_arguments != parent_instance->n_arguments ||
                instance->n_arguments != package->n_args) return false;
        for (size_t i = 0; i < parent_instance->n_arguments; i++) {
            const auto &argument = metadata->m_parent_arguments[i];
            if (!ASR::is_a<TypeParameter_t>(*argument.m_type)) {
                if (!ASRUtils::trait_type_argument_equal(
                        {argument.m_type, argument.m_type_declaration},
                        {parent_instance->m_arguments[i].m_type,
                            parent_instance->m_arguments[i].m_type_declaration})) return false;
                continue;
            }
            std::string binder = ASR::down_cast<TypeParameter_t>(argument.m_type)->m_param;
            for (size_t j = 0; j < package->n_args; j++) {
                if (binder != package->m_args[j]) continue;
                if (!ASRUtils::trait_type_argument_equal(
                        {instance->m_arguments[j].m_type,
                            instance->m_arguments[j].m_type_declaration},
                        {parent_instance->m_arguments[i].m_type,
                            parent_instance->m_arguments[i].m_type_declaration})) return false;
            }
        }
        return true;
    }

    void verify_generic_type(const Struct_t &x) {
        if (!x.m_generic) return;
        require_id(x.m_parent == nullptr || !check_external || generic_type_extends(x),
            "asr.verify.generic_type.not_extended",
            "A generic type's definition can extend only a generic type's definition, "
            "giving it its parameters or concrete types as type arguments, and an "
            "instance only the parent's instance for those arguments");
        if (ASR::is_a<GenericTypeDefinition_t>(*x.m_generic)) {
            verify_generic_type_definition(x,
                *ASR::down_cast<GenericTypeDefinition_t>(x.m_generic));
        } else if (ASRUtils::is_symbolic_generic_instance(x)) {
            verify_symbolic_generic_instance(x,
                *ASR::down_cast<GenericTypeInstance_t>(x.m_generic));
        } else {
            verify_generic_type_instance(x,
                *ASR::down_cast<GenericTypeInstance_t>(x.m_generic));
        }
    }

    // A symbolic instance is declared in the scope of a generic procedure or
    // of a generic type, and its type-parameter arguments are binders of that
    // generic. Inside a generic type the instance is another generic type
    // applied to the enclosing type's own parameters, such as Entry{U} inside
    // Vector{trait::U}.
    void verify_symbolic_generic_instance(const Struct_t &x,
            const GenericTypeInstance_t &instance) {
        SymbolTable *generic_scope = x.m_symtab->parent;
        auto *generic = ASR::down_cast<Template_t>(
            ASR::down_cast<ASR::symbol_t>(generic_scope->asr_owner));
        ASR::symbol_t *name_symbol = generic->m_symtab->get_symbol(generic->m_name);
        bool in_procedure = name_symbol && !ASR::is_a<Struct_t>(*name_symbol);
        bool in_generic_type = false;
        if (name_symbol && name_symbol != &x.base && ASR::is_a<Struct_t>(*name_symbol)) {
            in_generic_type = ASRUtils::generic_type_definition_metadata(
                *ASR::down_cast<Struct_t>(name_symbol)) != nullptr;
        }
        bool visible_definition = instance.m_definition &&
            symtab_in_scope(x.m_symtab, instance.m_definition);
        if (check_external && in_generic_type && visible_definition) {
            ASR::symbol_t *definition = ASRUtils::symbol_get_past_external(
                instance.m_definition);
            visible_definition = definition && ASR::is_a<Struct_t>(*definition) &&
                ASRUtils::generic_type_definition_metadata(
                    *ASR::down_cast<Struct_t>(definition));
        }
        require_id(visible_definition && (in_procedure || in_generic_type),
            "asr.verify.generic_type.symbolic_instance",
            "A symbolic generic type instance must be declared in a generic procedure "
            "or a generic type and reference a visible definition");
        for (size_t i = 0; i < instance.n_arguments; i++) {
            const auto &argument = instance.m_arguments[i];
            if (!argument.m_type || !ASR::is_a<TypeParameter_t>(*argument.m_type)) continue;
            ASR::symbol_t *declaration = argument.m_type_declaration
                ? ASRUtils::symbol_get_past_external(argument.m_type_declaration) : nullptr;
            require_id(declaration && ASRUtils::symbol_parent_symtab(declaration) ==
                    generic_scope && argument.n_evidence == 0,
                "asr.verify.generic_type.symbolic_instance",
                "The type arguments of a symbolic generic type instance that are type "
                "parameters must be binders of its generic procedure or generic type");
        }
    }

    // A derived type extends another derived type and nothing else. Every
    // member lookup, every dispatch and every layout decision walks this
    // chain, so a parent that is not a type is followed straight into the
    // wrong node.
    void visit_Struct(const Struct_t& x) {
        require_id(!x.m_is_sealed || !x.m_is_abstract,
            "asr.verify.struct.sealed_not_abstract",
            "A sealed type cannot be abstract");
        if (x.m_parent != nullptr) {
            ASR::symbol_t *parent = check_external
                ? ASRUtils::symbol_get_past_external(x.m_parent) : x.m_parent;
            // A sequence type fixes its storage layout, which is what makes
            // it usable across a COMMON block or a BIND(C) boundary; adding
            // an extension's components to it would move what the other side
            // of that boundary already agreed on.
            require_id(!x.m_is_sequence,
                "asr.verify.struct.sequence_type_not_extended",
                "'" + std::string(x.m_name) +
                "' is a sequence type, so it cannot extend another type");
            if (parent != nullptr && ASR::is_a<ASR::Struct_t>(*parent)) {
                require_id(!ASR::down_cast<ASR::Struct_t>(parent)->m_is_sealed,
                    "asr.verify.struct.parent_not_sealed",
                    "A sealed type cannot be extended");
                require_id(
                    !ASR::down_cast<ASR::Struct_t>(parent)->m_is_sequence,
                    "asr.verify.struct.sequence_type_not_extended",
                    "'" + std::string(x.m_name) + "' extends '" +
                    std::string(ASR::down_cast<ASR::Struct_t>(parent)->m_name)
                    + "', which is a sequence type");
            }
            require_id(parent != nullptr &&
                    (ASR::is_a<ASR::Struct_t>(*parent) ||
                     ASR::is_a<ASR::ExternalSymbol_t>(*parent)),
                "asr.verify.struct.parent_is_struct",
                "Struct::m_parent of '" + std::string(x.m_name) +
                "' must be a derived type, not " +
                ASRUtils::symbol_type_name(*x.m_parent));
            require_id(symtab_in_scope(current_symtab, x.m_parent),
                "asr.verify.struct.parent_in_scope",
                "Struct::m_parent of '" + std::string(x.m_name) +
                "' cannot point outside of its symbol table");
            if (check_external && parent != nullptr && ASR::is_a<ASR::Struct_t>(*parent)) {
                // A type that is not generic extends an instance, whose type
                // arguments are concrete, never a definition (TD-45).
                ASR::struct_generic_t *parent_generic =
                    ASR::down_cast<ASR::Struct_t>(parent)->m_generic;
                require_id(!parent_generic || x.m_generic ||
                        ASR::is_a<ASR::GenericTypeInstance_t>(*parent_generic),
                    "asr.verify.generic_type.not_extended",
                    "A generic type's definition can be extended only by a generic type");
            }
        }
        // A kind specialization names the type it was made from, which is
        // not a specialization itself.
        if (x.m_kind_template != nullptr) {
            ASR::symbol_t *kind_template = check_external
                ? ASRUtils::symbol_get_past_external(x.m_kind_template)
                : x.m_kind_template;
            require_id(kind_template != nullptr &&
                    ((ASR::is_a<ASR::Struct_t>(*kind_template) &&
                      ASR::down_cast<ASR::Struct_t>(
                        kind_template)->m_kind_template == nullptr) ||
                     ASR::is_a<ASR::ExternalSymbol_t>(*kind_template)),
                "asr.verify.struct.kind_template_is_struct",
                "Struct::m_kind_template of '" + std::string(x.m_name) +
                "' must be a derived type that is not a kind specialization");
            require_id(symtab_in_scope(current_symtab, x.m_kind_template),
                "asr.verify.struct.kind_template_in_scope",
                "Struct::m_kind_template of '" + std::string(x.m_name) +
                "' cannot point outside of its symbol table");
        }
        verify_generic_type(x);
        verify_type_trait_obligations(x);
        verify_deferred_bindings(x);
        verify_final_procedures(x);
        visit_UserDefinedType(x);
        // The signature is the type of an instance of this type, which is not
        // polymorphic: a backend lays an instance out from it, and a
        // `class(t)` is a separate StructType of the same members.
        require_id(x.m_struct_signature != nullptr &&
                ASR::is_a<ASR::StructType_t>(*x.m_struct_signature) &&
                ASR::down_cast<ASR::StructType_t>(x.m_struct_signature)->m_is_cstruct,
            "asr.verify.struct.signature_is_instance_type",
            "Struct::m_struct_signature of '" + std::string(x.m_name) +
            "' must be the StructType of an instance of the type, which is not polymorphic");
        if( !x.m_alignment ) {
            return ;
        }
        ASR::expr_t* aligned_expr_value = ASRUtils::expr_value(x.m_alignment);
        std::string msg = "Alignment should always evaluate to a constant expressions.";
        require(aligned_expr_value, msg);
        int64_t alignment_int = 0;
        require(ASRUtils::extract_value(aligned_expr_value, alignment_int), msg);
        require(alignment_int != 0 && (alignment_int & (alignment_int - 1)) == 0,
                "Alignment " + std::to_string(alignment_int) +
                " is not a positive power of 2.");
    }

    void visit_Enum(const Enum_t& x) {
        visit_UserDefinedType(x);
        require(x.m_type != nullptr,
            "The common type of EnumType cannot be nullptr. " +
            std::string(x.m_name) + " doesn't seem to follow this rule.");
        ASR::ttype_t* common_type = x.m_type;
        std::map<int64_t, int64_t> value2count;
        for( auto itr: x.m_symtab->get_scope() ) {
            ASR::Variable_t* itr_var = ASR::down_cast<ASR::Variable_t>(itr.second);
            require(itr_var->m_symbolic_value != nullptr,
                "All members of EnumType must have their values to be set. " +
                std::string(itr_var->m_name) + " doesn't seem to follow this rule in "
                + std::string(x.m_name) + " EnumType.");
            require(ASRUtils::check_equal_type(itr_var->m_type, common_type, nullptr, nullptr),
                "All members of EnumType must the same type. " +
                std::string(itr_var->m_name) + " doesn't seem to follow this rule in " +
                std::string(x.m_name) + " EnumType.");
            ASR::expr_t* value = ASRUtils::expr_value(itr_var->m_symbolic_value);
            int64_t value_int64 = -1;
            ASRUtils::extract_value(value, value_int64);
            if( value2count.find(value_int64) == value2count.end() ) {
                value2count[value_int64] = 0;
            }
            value2count[value_int64] += 1;
        }

        bool is_enumtype_correct = false;
        bool is_enum_integer = ASR::is_a<ASR::Integer_t>(*x.m_type);
        if( x.m_enum_value_type == ASR::enumtypeType::IntegerConsecutiveFromZero ) {
            is_enumtype_correct = (is_enum_integer &&
                                   (value2count.find(0) != value2count.end()) &&
                                   (value2count.size() == x.n_members));
            int64_t prev = -1;
            if( is_enumtype_correct ) {
                for( auto enum_value: value2count ) {
                    if( enum_value.first - prev != 1 ) {
                        is_enumtype_correct = false;
                        break ;
                    }
                    prev = enum_value.first;
                }
            }
        } else if( x.m_enum_value_type == ASR::enumtypeType::IntegerNotUnique ) {
            is_enumtype_correct = is_enum_integer && (value2count.size() != x.n_members);
        } else if( x.m_enum_value_type == ASR::enumtypeType::IntegerUnique ) {
            is_enumtype_correct = is_enum_integer && (value2count.size() == x.n_members);
        } else if( x.m_enum_value_type == ASR::enumtypeType::NonInteger ) {
            is_enumtype_correct = !is_enum_integer;
        }
        require(is_enumtype_correct, "Properties of enum value members don't match correspond "
                                     "to Enum::m_enum_value_type");
    }

    void visit_Union(const Union_t& x) {
        visit_UserDefinedType(x);
    }

    // Whether `function` is a signature that can mark an explicit receiver: a
    // message of a trait, also a generic one (a Template of the trait), or a
    // requirement that a trait constraint of its scope names, normalized from
    // a message, also a generic one (a Template that the constraint names).
    static bool is_trait_signature(const ASR::Function_t &function) {
        auto owner = [](const SymbolTable *s) -> const ASR::symbol_t* {
            return s && s->asr_owner && ASR::is_a<ASR::symbol_t>(*s->asr_owner)
                ? ASR::down_cast<ASR::symbol_t>(s->asr_owner) : nullptr;
        };
        auto required = [](const SymbolTable *scope, const ASR::symbol_t *requirement) {
            for (const auto &entry : scope->get_scope()) {
                if (!ASR::is_a<ASR::TraitConstraint_t>(*entry.second)) continue;
                auto *constraint = ASR::down_cast<ASR::TraitConstraint_t>(entry.second);
                for (size_t i = 0; i < constraint->n_requirements; i++) {
                    if (ASRUtils::symbol_get_past_external(
                            constraint->m_requirements[i].m_procedure) == requirement) {
                        return true;
                    }
                }
            }
            return false;
        };
        const SymbolTable *scope = function.m_symtab->parent;
        const ASR::symbol_t *unit = owner(scope);
        if (!unit) return false;
        if (ASR::is_a<ASR::Trait_t>(*unit) || required(scope, &function.base)) return true;
        if (!ASR::is_a<ASR::Template_t>(*unit)) return false;
        const SymbolTable *outer = ASR::down_cast<ASR::Template_t>(unit)->m_symtab->parent;
        const ASR::symbol_t *outer_unit = owner(outer);
        return (outer_unit && ASR::is_a<ASR::Trait_t>(*outer_unit)) ||
            (outer && required(outer, unit));
    }

    void visit_ScopedVariableAttribute(const ScopedVariableAttribute_t &x) {
        require(x.m_parent_symtab == current_symtab,
            "scoped attribute must belong to its declaring scope");
        require(x.m_is_volatile || x.m_is_asynchronous,
            "scoped attribute must specify volatile or asynchronous");
        require(x.m_variable != nullptr,
            "scoped attribute must reference a variable");
        require(symtab_in_scope(current_symtab, x.m_variable),
            "scoped attribute's variable must be visible in its scope");
        // Module files are verified before their externals are resolved.
        if (!check_external && is_a<ExternalSymbol_t>(*x.m_variable)) return;
        symbol_t *symbol = ASRUtils::symbol_get_past_external(x.m_variable);
        require(symbol != nullptr,
            "scoped attribute's variable must be resolved");
        require(is_a<Variable_t>(*symbol),
            "scoped attribute must reference a variable entity");
        require(ASRUtils::symbol_parent_symtab(symbol) != current_symtab,
            "local attributes must be recorded on the local variable");
    }

    void visit_Variable(const Variable_t &x) {
        if (x.m_ignore_tkr != nullptr) {
            require(ASRUtils::is_arg_dummy(x.m_intent),
                "ignore_tkr may only appear on a dummy argument");
            require(!x.m_value_attr,
                "ignore_tkr dummy argument cannot have the value attribute");
            require(x.m_ignore_tkr->m_type || x.m_ignore_tkr->m_kind ||
                    x.m_ignore_tkr->m_rank || x.m_ignore_tkr->m_device ||
                    x.m_ignore_tkr->m_contiguous,
                "ignore_tkr must have at least one flag enabled");
            if (x.m_ignore_tkr->m_type || x.m_ignore_tkr->m_kind || x.m_ignore_tkr->m_rank) {
                require(!ASRUtils::is_allocatable(x.m_type) &&
                        !ASRUtils::is_pointer(x.m_type) &&
                        x.n_codims == 0,
                    "ignore_tkr(t/k/r) dummy argument cannot be allocatable, pointer, or coarray");
                asr_t *owner = x.m_parent_symtab->asr_owner;
                if (owner != nullptr && is_a<symbol_t>(*owner) &&
                        is_a<Function_t>(*down_cast<symbol_t>(owner))) {
                    const ASR::FunctionType_t* ft = ASRUtils::get_FunctionType(
                        down_cast<Function_t>(down_cast<symbol_t>(owner)));
                    require(!ASRUtils::is_bindc_string_dummy_with_descriptor(*ft, x),
                        "ignore_tkr(t/k/r) dummy argument cannot be a bind(C) assumed-length character descriptor dummy");
                }
            }
            if (x.m_ignore_tkr->m_rank) {
                require(!ASRUtils::is_descriptor_dummy_for_ignore_tkr(&x),
                    "ignore_tkr(r) cannot appear on an assumed-shape or assumed-rank descriptor dummy");
            }
        }
        if (x.m_storage == storage_typeType::ResultArgument) {
            asr_t *owner = x.m_parent_symtab->asr_owner;
            require(is_a<symbol_t>(*owner) &&
                is_a<Function_t>(*down_cast<symbol_t>(owner)),
                "result argument must belong to a procedure");
            auto *function = down_cast<Function_t>(down_cast<symbol_t>(owner));
            require(function->m_return_var == nullptr &&
                ASRUtils::is_dummy_argument(*function, &x.base) &&
                (x.m_intent == intentType::Out || x.m_intent == intentType::InOut),
                "result argument must be an output dummy of a lowered function");
        }
        if (x.m_storage == storage_typeType::Association) {
            auto *value = ASRUtils::association_value(x);
            require_id(x.m_type && !ASRUtils::is_array(x.m_type) &&
                    !ASRUtils::is_pointer(x.m_type) && !ASRUtils::is_allocatable(x.m_type) &&
                    (ASR::is_a<StructType_t>(*x.m_type) ||
                     ASR::is_a<TraitObjectType_t>(*x.m_type) ||
                     ASR::is_a<Integer_t>(*x.m_type) || ASR::is_a<Real_t>(*x.m_type) ||
                     ASR::is_a<Complex_t>(*x.m_type) || ASR::is_a<Logical_t>(*x.m_type) ||
                     ASR::is_a<String_t>(*x.m_type) || ASR::is_a<CPtr_t>(*x.m_type)) &&
                    (x.m_intent == intentType::Local || x.m_intent == intentType::In) &&
                    x.m_presence == presenceType::Required && !x.m_symbolic_value &&
                    !x.m_value && !x.m_value_attr && !x.n_codims && value,
                "asr.verify.association.storage",
                "A data association is a once-bound scalar construct local, not an owner or pointer");
            require_id(!check_external || ASRUtils::association_is_definable(value) ||
                    x.m_intent == intentType::In,
                "asr.verify.association.definable",
                "A data association must preserve its selector's nondefinability");
            require_id(!check_external || !x.m_target_attr || ASRUtils::association_has_target(value),
                "asr.verify.association.target",
                "A data association cannot acquire TARGET from a selector without TARGET or POINTER");
        }
        if (contains_retained_result_storage(x.m_type)) {
            auto *scope_owner = x.m_parent_symtab ? x.m_parent_symtab->asr_owner : nullptr;
            require_id(ASR::is_a<TraitOwnerList_t>(*x.m_type) &&
                    x.m_intent == intentType::Local &&
                    x.m_storage == storage_typeType::Default &&
                    x.m_presence == presenceType::Required && !x.m_value_attr &&
                    !x.m_target_attr && !x.m_symbolic_value && !x.m_value &&
                    !x.m_type_declaration && !x.n_codims && scope_owner &&
                    ASR::is_a<symbol_t>(*scope_owner) &&
                    (ASR::is_a<Block_t>(*ASR::down_cast<symbol_t>(scope_owner)) ||
                     ASR::is_a<AssociateBlock_t>(*ASR::down_cast<symbol_t>(scope_owner))),
                "asr.verify.trait_results.local_storage",
                "A retained-result store must be an initially empty local of an executable scope");
        }
        // Erased values may only be copied between dictionary-sized scalars,
        // so arrays of them are dummies or pointer associations, never
        // value temporaries.
        if (x.m_type && ASRUtils::is_trait_erased(x.m_type)) {
            require_with_loc_id(!ASRUtils::is_allocatable(x.m_type) &&
                    (!ASRUtils::is_array(x.m_type) || ASRUtils::is_arg_dummy(x.m_intent) ||
                     ASRUtils::is_pointer(x.m_type)),
                "asr.verify.trait_erased.storage",
                "Erased values are stored only in scalars, dummies and pointer associations",
                x.base.base.loc);
        }
        if (x.m_type && ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(x.m_type))) {
            bool dummy = false;
            bool returned = false;
            Function_t *function = nullptr;
            if (x.m_parent_symtab && x.m_parent_symtab->asr_owner &&
                    ASR::is_a<symbol_t>(*x.m_parent_symtab->asr_owner) &&
                    ASR::is_a<Function_t>(*ASR::down_cast<symbol_t>(
                        x.m_parent_symtab->asr_owner))) {
                function = ASR::down_cast2<Function_t>(x.m_parent_symtab->asr_owner);
                returned = function->m_return_var &&
                    ASR::is_a<Var_t>(*function->m_return_var) &&
                    ASR::down_cast<Var_t>(function->m_return_var)->m_v == &x.base;
                for (size_t i = 0; i < function->n_args; i++) {
                    dummy |= function->m_args[i] && ASR::is_a<Var_t>(*function->m_args[i]) &&
                        ASR::down_cast<Var_t>(function->m_args[i])->m_v == &x.base;
                }
            }
            bool borrowed = (ASR::is_a<TraitObjectType_t>(*x.m_type) ||
                    ASRUtils::is_trait_array(x.m_type)) &&
                dummy && x.m_storage == storage_typeType::Default &&
                (x.m_intent == intentType::In || x.m_intent == intentType::InOut);
            // A function result lowered to a dummy is caller-provided storage.
            bool slot = (ASRUtils::is_trait_owner(x.m_type) ||
                    ASRUtils::is_trait_array_owner(x.m_type)) && dummy &&
                (x.m_storage == storage_typeType::Default ||
                 x.m_storage == storage_typeType::ResultArgument) &&
                ASRUtils::is_arg_dummy(x.m_intent);
            bool result = (ASRUtils::is_trait_owner(x.m_type) ||
                    ASRUtils::is_trait_array_owner(x.m_type)) && returned &&
                x.m_storage == storage_typeType::Default && x.m_intent == intentType::ReturnVar;
            bool pointer = ASRUtils::is_trait_pointer(x.m_type) && !returned &&
                ((dummy && x.m_storage == storage_typeType::Default &&
                  ASRUtils::is_arg_dummy(x.m_intent)) ||
                 (!dummy && x.m_intent == intentType::Local &&
                  x.m_parent_symtab && x.m_parent_symtab->asr_owner &&
                  ASR::is_a<symbol_t>(*x.m_parent_symtab->asr_owner) &&
                  !ASR::is_a<Union_t>(*ASR::down_cast<symbol_t>(
                      x.m_parent_symtab->asr_owner)) &&
                  (x.m_storage == storage_typeType::Default ||
                   x.m_storage == storage_typeType::Save)));
            bool null_initialized = pointer && !dummy &&
                (!x.m_symbolic_value || ASR::is_a<PointerNullConstant_t>(*x.m_symbolic_value)) &&
                (!x.m_value || ASR::is_a<PointerNullConstant_t>(*x.m_value));
            if (null_initialized && check_external) {
                for (auto *value : {x.m_symbolic_value, x.m_value}) {
                    if (!value) continue;
                    auto *source = typed_expr_type(value);
                    require_id(source && ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(source)),
                        "asr.verify.trait_pointer.null_contract",
                        "A null initializer must use the pointer's declared runtime trait contract");
                    visit_ttype(*source);
                    visit_ttype(*x.m_type);
                    require_id(ASRUtils::trait_contracts_equal(source, x.m_type),
                        "asr.verify.trait_pointer.null_contract",
                        "A null initializer must use the pointer's declared runtime trait contract");
                }
            }
            bool owner = (ASRUtils::is_trait_owner(x.m_type) ||
                    ASRUtils::is_trait_array_owning_type(x.m_type)) && !dummy &&
                x.m_intent == intentType::Local && x.m_parent_symtab &&
                x.m_parent_symtab->asr_owner &&
                ASR::is_a<symbol_t>(*x.m_parent_symtab->asr_owner) &&
                (x.m_storage == storage_typeType::Default || x.m_storage == storage_typeType::Save) &&
                !ASR::is_a<Union_t>(*ASR::down_cast<symbol_t>(
                    x.m_parent_symtab->asr_owner));
            bool association = x.m_storage == storage_typeType::Association &&
                ASR::is_a<TraitObjectType_t>(*x.m_type);
            // The variable of a host that an internal procedure designates
            // through its frame has no storage of its own.
            bool host_associated = x.m_storage == storage_typeType::HostAssociated;
            // The optional-argument pass passes an uninitialized local view
            // for an absent optional view argument, with a false presence
            // flag, so it is never accessed.
            bool absent = false;
            if (ASR::is_a<TraitObjectType_t>(*x.m_type) && !dummy &&
                    x.m_intent == intentType::Local &&
                    x.m_storage == storage_typeType::Default &&
                    !x.m_symbolic_value && !x.m_value && x.m_parent_symtab &&
                    x.m_parent_symtab->asr_owner &&
                    ASR::is_a<symbol_t>(*x.m_parent_symtab->asr_owner) &&
                    !ASR::is_a<Struct_t>(*ASR::down_cast<symbol_t>(
                        x.m_parent_symtab->asr_owner)) &&
                    !ASR::is_a<Union_t>(*ASR::down_cast<symbol_t>(
                        x.m_parent_symtab->asr_owner))) {
                AbsentViewActual uses(x);
                uses.visit_symbol(*ASR::down_cast<symbol_t>(x.m_parent_symtab->asr_owner));
                absent = uses.references == uses.actuals;
            }
            require_id((borrowed || owner || slot || result || pointer || association ||
                        absent || host_associated) &&
                    (x.m_presence == presenceType::Required ||
                        (borrowed && ASR::is_a<TraitObjectType_t>(*x.m_type))) &&
                    !x.m_value_attr &&
                    ((!x.m_symbolic_value && !x.m_value) || null_initialized ||
                        host_associated) &&
                    !x.m_type_declaration && !x.n_codims,
                "asr.verify.trait_view.borrowed_storage",
                "Trait storage must be an intent(in) or intent(inout) view, a required "
                "assumed-shape array of views, a scalar allocatable slot/result, or an "
                "initially unallocated local owner");
            if (slot || result || (pointer && dummy)) {
                auto *signature = ASRUtils::get_FunctionType(function);
                require_id(signature->m_abi != abiType::BindC &&
                        (!result || ((signature->m_abi == abiType::Source ||
                            signature->m_abi == abiType::ExternalUndefined) &&
                            !ASRUtils::is_bare_implicit_interface(*signature))) &&
                        !(signature->m_pure && (result || x.m_intent == intentType::Out)),
                    "asr.verify.trait_owner.slot_effects",
                    "An allocatable trait slot or result requires the source ABI and proven lifecycle effects");
                require_id(!slot || x.m_intent != intentType::Out ||
                        (!function->m_side_effect_free && !function->m_deterministic),
                    "asr.verify.trait_owner.entry_effects",
                    "A trait OUT-slot procedure must retain its unchecked entry cleanup effects");
            }
        }
        if (x.m_storage == storage_typeType::TemporaryValue) {
            asr_t *owner = x.m_parent_symtab->asr_owner;
            bool valid_owner = owner != nullptr && (
                owner->type == asrType::unit ||
                (is_a<symbol_t>(*owner) && (
                    is_a<Function_t>(*down_cast<symbol_t>(owner)) ||
                    is_a<Program_t>(*down_cast<symbol_t>(owner)) ||
                    is_a<Block_t>(*down_cast<symbol_t>(owner)) ||
                    is_a<AssociateBlock_t>(*down_cast<symbol_t>(owner)))));
            require_id(valid_owner,
                "asr.verify.variable.temporary_value.owner",
                "temporary value variable must belong to a program, procedure, "
                "block, associate block, or global scope");
            require_id(x.m_intent == intentType::Local &&
                    x.m_symbolic_value == nullptr &&
                    x.m_value == nullptr &&
                    x.m_common_block == nullptr &&
                    x.n_codims == 0,
                "asr.verify.variable.temporary_value",
                "temporary value variable must be a plain local without an initializer");
        }
        std::string current_name_copy = current_name;
        current_name = x.m_name;
        variable_dependencies.clear();
        ASR::symbol_t *var_host = enclosing_procedure(current_symtab);
        if (check_nested_vars ||
                (var_host != nullptr &&
                 declares_frame_type(ASRUtils::symbol_symtab(var_host)))) {
            verify_no_frame_call_in_declaration(x);
        }
        // An assumed-size dummy `a(n, *)` has no extent in its last
        // dimension, so it is passed as its data alone, never as a
        // descriptor of the actual argument. Only a polymorphic dummy needs
        // a descriptor, for the dynamic type. A rank one `a(*)` has the
        // same dimensions as `a(:)`, so only its physical type tells them
        // apart and it cannot be checked here.
        if (x.m_type && ASRUtils::is_arg_dummy(x.m_intent) &&
                ASR::is_a<ASR::Array_t>(*x.m_type) &&
                !ASRUtils::is_class_type(ASRUtils::type_get_past_array(x.m_type))) {
            ASR::Array_t* array = ASR::down_cast<ASR::Array_t>(x.m_type);
            bool assumed_size = array->n_dims >= 2 &&
                array->m_dims[array->n_dims - 1].m_length == nullptr;
            for (size_t i = 0; i + 1 < array->n_dims; i++) {
                assumed_size = assumed_size && array->m_dims[i].m_length != nullptr;
            }
            require_id(!assumed_size ||
                array->m_physical_type != ASR::DescriptorArray,
                "asr.verify.variable.assumed_size_descriptor",
                "assumed-size dummy argument '" + std::string(x.m_name) +
                    "' must not have physical type \"DescriptorArray\"")
        }
        // A compile time value is stored into the variable's own storage,
        // so a value whose type disagrees with the declaration produces a
        // store LLVM rejects. The frontend casts such initializers; a graph
        // from another producer may not have.
        for (ASR::expr_t *initial : {x.m_symbolic_value, x.m_value}) {
            ASR::ttype_t *initial_type = typed_expr_type(initial);
            if (diagnostics.has_error() || initial_type == nullptr
                    || x.m_type == nullptr) {
                continue;
            }
            bool scalar_struct_initializer =
                ASR::is_a<ASR::StructConstant_t>(*initial)
                || ASR::is_a<ASR::StructConstructor_t>(*initial);
            if (ASRUtils::is_array(x.m_type)
                    && !ASRUtils::is_array(initial_type)
                    && ASR::is_a<ASR::StructType_t>(
                        *ASRUtils::type_get_past_array(x.m_type))
                    && scalar_struct_initializer) {
                require_id(false,
                    "asr.verify.variable.array_struct_initializer_is_array",
                    "Variable '" + std::string(x.m_name) +
                        "' is an array of derived type, so its initializer "
                        "must be an array expression");
            }
            ASR::ttype_t *declared = ASRUtils::type_get_past_array(
                ASRUtils::type_get_past_allocatable_pointer(x.m_type));
            ASR::ttype_t *actual = ASRUtils::type_get_past_array(
                ASRUtils::type_get_past_allocatable_pointer(initial_type));
            // A character initializer is padded or truncated to the
            // declared length, so the two legitimately differ. A kind at or
            // above the parameterized derived type sentinel is a type
            // parameter rather than a storage size, and a parameterized type
            // carries it on the declaration or on the initializer depending
            // on where it has been substituted, so it is not comparable.
            if (is_struct_like_type(declared) || is_procedure_type(declared)
                    || is_struct_like_type(actual) || is_procedure_type(actual)
                    || ASR::is_a<ASR::String_t>(*declared)
                    || ASRUtils::extract_kind_from_ttype_t(declared) >= 1000
                    || ASRUtils::extract_kind_from_ttype_t(actual) >= 1000) {
                continue;
            }
            require_id(
                ASRUtils::check_equal_type(
                    declared, actual, nullptr, nullptr),
                "asr.verify.variable.initializer_type_matches",
                "Variable '" + std::string(x.m_name) + "' initializer type " +
                    ASRUtils::get_type_code(actual) +
                    " does not match declared type " +
                    ASRUtils::get_type_code(declared));
        }
        SymbolTable *symtab = x.m_parent_symtab;
        require(symtab != nullptr,
            "Variable::m_parent_symtab cannot be nullptr");
        require(symtab->get_symbol(std::string(x.m_name)) != nullptr,
            "Variable '" + std::string(x.m_name) + "' not found in parent_symtab symbol table");
        symbol_t *symtab_sym = symtab->get_symbol(std::string(x.m_name));
        const symbol_t *current_sym = &x.base;
        require(symtab_sym == current_sym,
            "Variable's parent symbol table does not point to it");
        require(current_symtab == symtab,
            "Variable's parent-symbolTable and actuall parent symbolTable don't match (Maybe inserted from another symbolTable)");
        require(id_symtab_map.find(symtab->counter) != id_symtab_map.end(),
            "Variable::m_parent_symtab must be present in the ASR ("
                + std::string(x.m_name) + ")");
        if (x.m_type && ASRUtils::is_array(x.m_type)) {
            require(array_memory_space(x.m_type)
                        == ASR::memory_spaceType::Global
                    || !is_host_only_scope(symtab),
                "Variable '" + std::string(x.m_name) + "' is host code, so "
                "its array cannot live in a device memory space");
        }

        ASR::asr_t* asr_owner = symtab->asr_owner;
        bool is_module = false, is_struct = false;
        if( ASR::is_a<ASR::symbol_t>(*asr_owner)) {
            ASR::symbol_t* asr_owner_sym = ASR::down_cast<ASR::symbol_t>(asr_owner);
            if (ASR::is_a<ASR::Module_t>(*asr_owner_sym)) {
                is_module = true;
            }
            if (ASR::is_a<ASR::Struct_t>(*asr_owner_sym)) {
                is_struct = true;
            }
        }
        // Classifying an initializer looks through ExternalSymbol, which is
        // possible only once external symbols are resolved (a module file
        // is verified with check_external=false before that), so the check
        // runs then.
        if( check_external && symtab->parent != nullptr &&
            !is_module && !is_struct) {
            // For now restrict this check only to variables which are present
            // inside symbols which have a body.
            ASR::ArrayConstructor_t *array_construct = nullptr;
            if (x.m_symbolic_value && ASR::is_a<ASR::ArrayConstructor_t>(*x.m_symbolic_value)) {
                array_construct = ASR::down_cast<ASR::ArrayConstructor_t>(x.m_symbolic_value);
            }

            if (array_construct && array_construct->n_args > 0) {
                for (size_t j = 0; j < array_construct->n_args; j++) {
                    // An element is constant, or has a folded constant value,
                    // as for `is_value_constant` of the array constructor.
                    ASR::expr_t *element = array_construct->m_args[j];
                    require( (x.m_symbolic_value == nullptr && x.m_value == nullptr) ||
                            (x.m_symbolic_value != nullptr && x.m_value != nullptr) ||
                            (x.m_symbolic_value != nullptr && (ASRUtils::is_value_constant(element) ||
                                ASRUtils::is_value_constant(ASRUtils::expr_value(element)))) ||
                            (_inside_template && x.m_storage == ASR::storage_typeType::Parameter &&
                                ASRUtils::reads_valueless_parameter(x.m_symbolic_value)),
                            "Initialisation of " + std::string(x.m_name) +
                            " must reduce to a compile time constant.");
                }
            } else {
                require( (x.m_symbolic_value == nullptr && x.m_value == nullptr) ||
                        (x.m_symbolic_value != nullptr && x.m_value != nullptr) ||
                        (x.m_symbolic_value != nullptr && ASRUtils::is_value_constant(x.m_symbolic_value)) ||
                        ASRUtils::is_entry_initialized_local(x) ||
                        ASRUtils::is_host_associated(x) ||
                        (_inside_template && x.m_storage == ASR::storage_typeType::Parameter &&
                            ASRUtils::reads_valueless_parameter(x.m_symbolic_value)),
                        "Initialisation of " + std::string(x.m_name) +
                        " must reduce to a compile time constant.");
                if (ASRUtils::is_entry_initialized_local(x)) {
                    const Variable_t* undefined = ASRUtils::undefined_local_on_entry(
                        x.m_symbolic_value, x.m_parent_symtab);
                    require(undefined == nullptr,
                        "The initializer of " + std::string(x.m_name) +
                        ", evaluated on entry, references the local " +
                        (undefined ? std::string(undefined->m_name) : "") +
                        ", which is not defined on entry");
                }
            }
        }
        if(ASRUtils::is_character(*x.m_type)){
            String_t* str = down_cast<String_t>(ASRUtils::extract_type(x.m_type));
            require(str->m_len_kind != ASR::ImplicitLength,
                "Variable symbol of string type can't have a length of kind \"ImplicitLength\"")
            if(str->m_len_kind == ASR::ExistentialLength){
                require(ASRUtils::is_array(x.m_type),
                    "Variable of string type with length kind \"ExistentialLength\" must be an array");
            }
            if(str->m_len_kind == ASR::DeferredLength){
                /* 
                    String type Varaible + DeferredLength ==> Must be allocatable or pointer(atleast for Fortran frontend)
                    String type Expressions + DeferredLength ==> Dont' have to be allocatable or pointer.
                */ 
                require(ASRUtils::is_allocatable(x.m_type) || ASRUtils::is_pointer(x.m_type) ,
                    "Variable of string type with length kind \"DeferredLength\" must be allocatable OR pointer");
            }
            if(x.m_abi == abiType::BindC && 
                x.m_intent != ASR::Local /*Input OR Output*/){
                if(ASRUtils::is_string_only(x.m_type) && 
                    str->m_physical_type == CChar){ // Exclude array of strings
                    if(str->m_len_kind != ASR::DeferredLength
                            && str->m_len_kind != ASR::AssumedLength){
                        require(str->m_len_kind == ASR::ExpressionLength, 
                            "Cbind character variable that isn't local must have length kind \"ExpressionLength\"");
                        if (check_external || ASR::is_a<ASR::IntegerConstant_t>(*str->m_len)) {
                            int64_t len = 0; ASRUtils::extract_value(str->m_len, len);
                            require(len == 1,
                                "Cbind character variable that isn't local must have length 1");
                        }
                    }
                }
            }
            if(str->m_physical_type == ASR::CChar){
                require(x.m_intent != ASR::Local,
                    "CChar-string-physical type shouldn't be used with local variables");
            }
            if(str->m_len_kind == ASR::AssumedLength && 
                x.m_storage !=ASR::Parameter &&
                !ASRUtils::is_host_associated(x) &&
                !ASRUtils::is_pointer(x.m_type) /*Tolerate pointer*/){
                require(x.m_intent != ASR::Local,
                    "AssumedLength-string variable should be a dummy variable (intent IN or OUT or INOUT) or a function return variable.");
            }
        }
        std::unordered_set<const StructType_t*> saved_visited_struct_types;
        saved_visited_struct_types.swap(visited_struct_types[current_symtab]);
        if (x.m_symbolic_value)
            visit_expr(*x.m_symbolic_value);
        if (x.m_value)
             visit_expr(*x.m_value);
        _return_var_or_intent_out = x.m_intent == ASR::intentType::Out ||
                                    x.m_intent == ASR::intentType::InOut ||
                                    x.m_intent == ASR::intentType::ReturnVar;
        if (is_struct) {
            visit_member_type(*x.m_type);
        } else {
            visit_ttype(*x.m_type);
        }
        _return_var_or_intent_out = false;

        for (size_t i = 0; i < x.n_codims; i++) {
            if (x.m_codims[i].m_start) {
                visit_expr(*x.m_codims[i].m_start);
            }
            if (x.m_codims[i].m_end) {
                visit_expr(*x.m_codims[i].m_end);
            }
        }
        visited_struct_types[current_symtab].swap(saved_visited_struct_types);

        verify_unique_dependencies(x.m_dependencies, x.n_dependencies,
                                   x.m_name, x.base.base.loc);

        // Verify dependencies
        for( size_t i = 0; i < x.n_dependencies; i++ ) {
            require(std::find(
                variable_dependencies.begin(),
                variable_dependencies.end(),
                std::string(x.m_dependencies[i])
            ) != variable_dependencies.end(),
                "Variable " + std::string(x.m_name) + " doesn't depend on " +
                std::string(x.m_dependencies[i]) + " but is found in its dependency list.");
        }

        for( size_t i = 0; i < variable_dependencies.size(); i++ ) {
            require(present(x.m_dependencies, x.n_dependencies, variable_dependencies[i]),
                "Variable " + std::string(x.m_name) + " depends on " +
                std::string(variable_dependencies[i]) + " but isn't found in its dependency list.");
        }
        if ( ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(x.m_type)) ) {
            require(x.m_type_declaration != nullptr,
                "Variable " + std::string(x.m_name) + " of type StructType must have a type declaration.");
        }
        // The declared type of a variable is what the backend asks for its
        // layout, and a procedure pointer names the procedure it points at.
        // Anything else is a symbol the backend cannot make a type from.
        if (x.m_type_declaration != nullptr) {
            ASR::symbol_t *decl = check_external
                ? ASRUtils::symbol_get_past_external(x.m_type_declaration)
                : x.m_type_declaration;
            require_id(decl != nullptr &&
                    (ASR::is_a<ASR::Struct_t>(*decl) ||
                     ASR::is_a<ASR::Enum_t>(*decl) ||
                     ASR::is_a<ASR::Union_t>(*decl) ||
                     ASR::is_a<ASR::Function_t>(*decl) ||
                     ASR::is_a<ASR::Variable_t>(*decl) ||
                     ASR::is_a<ASR::ExternalSymbol_t>(*decl)),
                "asr.verify.variable.type_declaration_is_type",
                "Variable '" + std::string(x.m_name) +
                "' declares its type with " +
                ASRUtils::symbol_type_name(*x.m_type_declaration) +
                ", which does not name a type or a procedure");
            // An unresolved ExternalSymbol says nothing about what it names,
            // so what it declares can only be checked once it resolves.
            bool declares_a_type = decl == nullptr ||
                ASR::is_a<ASR::ExternalSymbol_t>(*decl) ||
                ASR::is_a<ASR::Struct_t>(*decl) ||
                ASR::is_a<ASR::Enum_t>(*decl) ||
                ASR::is_a<ASR::Union_t>(*decl);
            bool needs_a_type = ASR::is_a<ASR::StructType_t>(
                    *ASRUtils::extract_type(x.m_type)) ||
                ASRUtils::is_class_type(ASRUtils::extract_type(x.m_type));
            require_id(!needs_a_type || declares_a_type,
                "asr.verify.variable.type_declaration_is_type",
                "Variable '" + std::string(x.m_name) +
                "' has a derived type but declares it with " +
                ASRUtils::symbol_type_name(*x.m_type_declaration));
            // Whatever scope the named symbol belongs to must still hold it.
            // A pass that drops a procedure, or the import of one, that it
            // thought unused leaves the variable naming a symbol no lookup
            // can reach any more.
            SymbolTable *owner =
                ASRUtils::symbol_parent_symtab(x.m_type_declaration);
            require_id(owner != nullptr &&
                    owner->get_symbol(std::string(ASRUtils::symbol_name(
                        x.m_type_declaration))) == x.m_type_declaration,
                "asr.verify.variable.type_declaration_resolves",
                "Variable '" + std::string(x.m_name) +
                "' declares its type with '" +
                std::string(ASRUtils::symbol_name(x.m_type_declaration)) +
                "', which its own scope no longer holds");
            // An abstract type exists to be extended, never to be an entity
            // of its own: it may have deferred bindings with no body, so a
            // non-polymorphic entity of that type has no dispatch target.
            if (decl != nullptr && ASR::is_a<ASR::Struct_t>(*decl) &&
                    ASR::down_cast<ASR::Struct_t>(decl)->m_is_abstract &&
                    !declares_unlimited_polymorphic(
                        ASR::down_cast<ASR::Struct_t>(decl))) {
                // A member of Reference type refers to a variable of the
                // referenced type.
                ASR::ttype_t *declared = ASRUtils::is_reference(x.m_type)
                    ? ASR::down_cast<ASR::Reference_t>(x.m_type)->m_type : x.m_type;
                require_id(ASRUtils::is_class_type(
                        ASRUtils::extract_type(declared)),
                    "asr.verify.variable.abstract_type_not_instantiated",
                    "Variable '" + std::string(x.m_name) +
                    "' has the abstract type '" +
                    std::string(ASR::down_cast<ASR::Struct_t>(decl)->m_name) +
                    "', which only a polymorphic entity may have");
            }
            require_id(
                symtab_in_scope(current_symtab, x.m_type_declaration),
                "asr.verify.variable.type_declaration_in_scope",
                "Variable '" + std::string(x.m_name) +
                "' declares its type with '" +
                std::string(ASRUtils::symbol_name(x.m_type_declaration)) +
                "', which is not in scope");
        }

        // Verify pass_attr and self_argument consistency
        bool is_proc_pointer = ASRUtils::is_symbol_procedure_variable(
            const_cast<ASR::symbol_t*>(&x.base));
        bool is_struct_member = is_struct;
        // Pass on a data dummy marks the explicit receiver of a bodyless
        // trait signature: a trait message, or a constraint's requirement
        // normalized from one, which takes it first.
        bool trait_receiver = false;
        if (x.m_pass_attr == ASR::pass_attrType::Pass && !is_proc_pointer &&
                x.m_parent_symtab && x.m_parent_symtab->asr_owner &&
                ASR::is_a<ASR::symbol_t>(*x.m_parent_symtab->asr_owner) &&
                ASR::is_a<ASR::Function_t>(*ASR::down_cast<ASR::symbol_t>(
                    x.m_parent_symtab->asr_owner))) {
            auto *owner = ASR::down_cast2<ASR::Function_t>(x.m_parent_symtab->asr_owner);
            trait_receiver = owner->n_body == 0 &&
                ASRUtils::get_FunctionType(owner)->m_deftype == ASR::deftypeType::Interface &&
                ASRUtils::trait_message_receiver(*owner) < owner->n_args &&
                ASRUtils::EXPR2VAR(owner->m_args[ASRUtils::trait_message_receiver(*owner)]) ==
                    &x && x.m_self_argument == nullptr && is_trait_signature(*owner);
        }
        if (x.m_pass_attr == ASR::pass_attrType::Pass ||
            x.m_pass_attr == ASR::pass_attrType::NoPass) {
            require_id(trait_receiver || (is_proc_pointer && is_struct_member),
                "asr.verify.variable.pass_attr",
                "Variable '" + std::string(x.m_name) +
                "' has Pass/NoPass but is neither a procedure pointer component of a "
                "struct nor the receiver of a trait signature.");
        }
        if (x.m_pass_attr == ASR::pass_attrType::NotMethod) {
            require(x.m_self_argument == nullptr,
                "Variable '" + std::string(x.m_name) +
                "' has pass_attr=NotMethod but self_argument is set.");
        }
        if (x.m_pass_attr == ASR::pass_attrType::NoPass) {
            require(x.m_self_argument == nullptr,
                "Variable '" + std::string(x.m_name) +
                "' has pass_attr=NoPass but self_argument is set.");
        }
        if (x.m_common_block != nullptr) {
            verify_common_block_variable(x);
        }
        if (ASRUtils::is_reference(x.m_type)) {
            verify_reference_member(x);
        }
        if (ASRUtils::is_host_associated(x)) {
            verify_host_associated_variable(x);
        }

        current_name = current_name_copy;
    }

    // A member of Reference type holds the address of a variable of the
    // referenced type. A derived type is laid out from its declaration.
    void verify_reference_member(const Variable_t &x) {
        ASR::ttype_t *referenced = ASR::down_cast<ASR::Reference_t>(x.m_type)->m_type;
        require_id(x.m_symbolic_value == nullptr && x.m_value == nullptr,
            "asr.verify.reference.member_initializer",
            "the reference member '" + std::string(x.m_name) +
            "' cannot have an initial value");
        if (ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(referenced))) {
            require_id(x.m_type_declaration != nullptr,
                "asr.verify.reference.member_type_declaration",
                "the reference member '" + std::string(x.m_name) +
                "' references a derived type, so it must declare it");
        }
    }

    // A HostAssociated variable denotes the variable that its symbolic_value
    // designates through the frame dummy argument of its own procedure, or in
    // a thunk of a procedure value the frame slot of its host, and it is bound
    // when the procedure is entered. The messages are built only when a check
    // fails: there is one such variable per host entity that each internal
    // procedure uses.
    void verify_host_associated_variable(const Variable_t &x) {
        auto var = [&x]() {
            return "the host associated variable '" + std::string(x.m_name) + "'";
        };
        if (!(x.m_intent == ASR::intentType::Local &&
                x.m_value == nullptr && x.m_common_block == nullptr &&
                x.n_codims == 0)) {
            require_id(false, "asr.verify.host_associated.local",
                var() + " must be a local variable without a value, a common "
                "block or codimensions");
        }
        ASR::asr_t *owner = x.m_parent_symtab->asr_owner;
        ASR::Function_t *procedure = nullptr;
        if (ASR::is_a<ASR::symbol_t>(*owner) && ASR::is_a<ASR::Function_t>(
                *ASR::down_cast<ASR::symbol_t>(owner))) {
            procedure = ASR::down_cast<ASR::Function_t>(
                ASR::down_cast<ASR::symbol_t>(owner));
        }
        if (procedure == nullptr) {
            require_id(false, "asr.verify.host_associated.procedure",
                var() + " must be declared by a procedure");
            return;
        }
        for (size_t i = 0; i < procedure->n_args; i++) {
            if (ASR::is_a<ASR::Var_t>(*procedure->m_args[i]) &&
                    ASR::down_cast<ASR::Var_t>(procedure->m_args[i])->m_v
                        == &x.base) {
                require_id(false, "asr.verify.host_associated.not_argument",
                    var() + " cannot be a dummy argument");
            }
        }
        ASR::StructInstanceMember_t *designator = nullptr;
        if (x.m_symbolic_value != nullptr &&
                ASR::is_a<ASR::StructInstanceMember_t>(*x.m_symbolic_value)) {
            designator = ASR::down_cast<ASR::StructInstanceMember_t>(
                x.m_symbolic_value);
        }
        // The frame is a variable, or an element of the frame slots of the
        // thunk pools of the host: `slots(i)%p`
        ASR::expr_t *frame_designator = designator != nullptr &&
            ASRUtils::get_reference_member(*designator) != nullptr
            ? designator->m_v : nullptr;
        if (frame_designator != nullptr &&
                ASR::is_a<ASR::StructInstanceMember_t>(*frame_designator)) {
            ASR::expr_t *slot = ASR::down_cast<ASR::StructInstanceMember_t>(
                frame_designator)->m_v;
            frame_designator = ASR::is_a<ASR::ArrayItem_t>(*slot)
                ? ASR::down_cast<ASR::ArrayItem_t>(slot)->m_v : nullptr;
        }
        ASR::symbol_t *frame = frame_designator != nullptr &&
            ASR::is_a<ASR::Var_t>(*frame_designator)
            ? ASR::down_cast<ASR::Var_t>(frame_designator)->m_v : nullptr;
        bool frame_is_dummy = false;
        for (size_t i = 0; frame != nullptr && i < procedure->n_args; i++) {
            frame_is_dummy = frame_is_dummy ||
                (ASR::is_a<ASR::Var_t>(*procedure->m_args[i]) &&
                 ASR::down_cast<ASR::Var_t>(procedure->m_args[i])->m_v == frame);
        }
        bool frame_is_host_slot = frame != nullptr &&
            ASR::is_a<ASR::Variable_t>(*frame) &&
            ASRUtils::is_frame_slot(*ASR::down_cast<ASR::Variable_t>(frame)) &&
            ASRUtils::symbol_parent_symtab(frame) == procedure->m_symtab->parent;
        if (!frame_is_dummy && !frame_is_host_slot) {
            require_id(false, "asr.verify.host_associated.designator",
                var() + " must be bound to a reference member of a dummy "
                "argument of its own procedure, or of the frame slot of its "
                "host");
            return;
        }
        // It has the type of the variable that the member references
        ASR::ttype_t *referenced = ASR::down_cast<ASR::Reference_t>(
            ASRUtils::get_reference_member(*designator)->m_type)->m_type;
        if (!same_variable_type(x.m_type, referenced, nullptr, nullptr)) {
            require_id(false, "asr.verify.host_associated.type",
                var() + " has type " +
                ASRUtils::type_to_str_python_symbol(x.m_type, nullptr) +
                ", but the reference member it is bound to references " +
                ASRUtils::type_to_str_python_symbol(referenced, nullptr));
        }
    }

    // A Reference is the type of a member of a derived type, and of nothing
    // else: not of a variable, an expression or a part of another type.
    void visit_member_type(const ttype_t &t) {
        if (ASR::is_a<ASR::Reference_t>(t)) {
            visit_ttype(*ASR::down_cast<ASR::Reference_t>(&t)->m_type);
        } else {
            visit_ttype(t);
        }
    }

    void visit_Reference(const Reference_t &x) {
        require_id(false, "asr.verify.reference.member_only",
            "a reference type can only be the type of a member of a "
            "derived type");
        visit_ttype(*x.m_type);
    }

    // The type of a designator agrees with the type of the variable it is
    // referenced as in everything that fixes the representation of that
    // variable.
    static bool same_variable_type(ASR::ttype_t *a, ASR::ttype_t *b,
            ASR::expr_t *a_expr, ASR::expr_t *b_expr) {
        if (ASRUtils::is_allocatable(a) != ASRUtils::is_allocatable(b) ||
                ASRUtils::is_pointer(a) != ASRUtils::is_pointer(b) ||
                ASRUtils::is_array(a) != ASRUtils::is_array(b) ||
                ASRUtils::is_class_type(ASRUtils::extract_type(a)) !=
                    ASRUtils::is_class_type(ASRUtils::extract_type(b))) {
            return false;
        }
        if (ASRUtils::is_array(a) &&
                (ASRUtils::extract_n_dims_from_ttype(a) !=
                    ASRUtils::extract_n_dims_from_ttype(b) ||
                 ASRUtils::extract_physical_type(a) !=
                    ASRUtils::extract_physical_type(b))) {
            return false;
        }
        return ASRUtils::types_equal(a, b, a_expr, b_expr, false);
    }

    // A FrameAddress names a frame entry: an internal procedure, visible
    // here, whose last dummy argument is a type(c_ptr) value dummy, through
    // which it takes its frame. The nested_vars pass replaces it.
    void visit_FrameAddress(const FrameAddress_t &x) {
        BaseWalkVisitor<VerifyVisitor>::visit_FrameAddress(x);
        ASR::symbol_t *proc_host = enclosing_procedure(
            ASRUtils::symbol_parent_symtab(x.m_procedure));
        bool host_lowered = check_nested_vars ||
            (proc_host != nullptr &&
             declares_frame_type(ASRUtils::symbol_symtab(proc_host)));
        require_id(!host_lowered,
            "asr.verify.nested_vars.frame_address",
            "the address of the frame of '" + std::string(
                ASRUtils::symbol_name(x.m_procedure)) + "' remains after the "
            "nested_vars pass");
        require_id(symtab_in_scope(current_symtab, x.m_procedure),
            "asr.verify.frame_address.scope",
            "the procedure '" + std::string(ASRUtils::symbol_name(
                x.m_procedure)) + "' of a frame address is not visible here");
        require_id(x.m_type != nullptr && ASR::is_a<ASR::CPtr_t>(*x.m_type) &&
            x.m_value == nullptr, "asr.verify.frame_address.type",
            "a frame address must be a type(c_ptr) without a value");
        require_id(ASRUtils::is_frame_entry(x.m_procedure),
            "asr.verify.frame_address.procedure",
            "the procedure '" + std::string(ASRUtils::symbol_name(
                x.m_procedure)) + "' of a frame address must be an internal "
            "procedure whose last dummy argument is a type(c_ptr) value");
    }

    void visit_BindReference(const BindReference_t &x) {
        BaseWalkVisitor<VerifyVisitor>::visit_BindReference(x);
        if (diagnostics.has_error()) {
            return;
        }
        ASR::Variable_t *member = nullptr;
        if (ASR::is_a<ASR::StructInstanceMember_t>(*x.m_reference)) {
            member = ASRUtils::get_reference_member(
                *ASR::down_cast<ASR::StructInstanceMember_t>(x.m_reference));
        }
        require_id(member != nullptr,
            "asr.verify.bind_reference.target",
            "a reference can only be bound to a member of reference type");
        bool designator = false;
        if (ASR::is_a<ASR::Var_t>(*x.m_variable)) {
            designator = ASR::is_a<ASR::Variable_t>(*ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::Var_t>(x.m_variable)->m_v));
        } else if (ASR::is_a<ASR::StructInstanceMember_t>(*x.m_variable)) {
            designator = ASRUtils::get_reference_member(
                *ASR::down_cast<ASR::StructInstanceMember_t>(x.m_variable)) != nullptr;
        }
        require_id(designator,
            "asr.verify.bind_reference.variable",
            "a reference must refer to a variable or to the variable a "
            "reference member refers to");
        if (member == nullptr || !designator) {
            return;
        }
        ASR::ttype_t *referenced =
            ASR::down_cast<ASR::Reference_t>(member->m_type)->m_type;
        // The message is built only when the check fails
        if (!same_variable_type(ASRUtils::expr_type(x.m_reference),
                ASRUtils::expr_type(x.m_variable), x.m_reference, x.m_variable) ||
                !same_variable_type(referenced, ASRUtils::expr_type(x.m_variable),
                    nullptr, nullptr)) {
            require_id(false, "asr.verify.bind_reference.type",
                "the variable bound to the reference member '" +
                std::string(member->m_name) + "' has type " +
                ASRUtils::type_to_str_python_symbol(ASRUtils::expr_type(x.m_variable), nullptr) +
                ", but the member references " +
                ASRUtils::type_to_str_python_symbol(referenced, nullptr));
        }
    }

    // A variable in a common block has no storage of its own: the block's
    // view of its own scope places it, and nothing about the variable may
    // ask for storage elsewhere or of a size known only at run time.
    void verify_common_block_variable(const Variable_t &x) {
        std::string var = "Variable '" + std::string(x.m_name) + "'";
        require_id(ASR::is_a<ASR::CommonBlock_t>(*x.m_common_block),
            "asr.verify.variable.common_block",
            var + " names " + ASRUtils::symbol_type_name(*x.m_common_block) +
            " as its common block");
        ASR::CommonBlock_t *block =
            ASR::down_cast<ASR::CommonBlock_t>(x.m_common_block);
        require_id(block->m_parent_symtab == x.m_parent_symtab &&
                x.m_parent_symtab->get_symbol(std::string(block->m_name)) ==
                    x.m_common_block,
            "asr.verify.variable.common_block",
            var + " must be in a common block view of its own scope");
        bool placed = false;
        for (size_t i = 0; i < block->n_members && !placed; i++) {
            placed = block->m_members[i] == &x.base;
        }
        for (size_t i = 0; i < block->n_associations && !placed; i++) {
            placed = block->m_associations[i].m_variable == &x.base;
        }
        require_id(placed,
            "asr.verify.variable.common_block",
            var + " is not placed by the common block view it names");
        require_id(x.m_intent == ASR::intentType::Local &&
                (x.m_storage == ASR::storage_typeType::Default ||
                 x.m_storage == ASR::storage_typeType::Save) &&
                x.m_abi == ASR::abiType::Source &&
                x.m_bindc_name == nullptr &&
                x.n_codims == 0 &&
                !ASRUtils::is_allocatable(x.m_type),
            "asr.verify.variable.common_block_storage",
            var + " is in a common block, so it cannot be a dummy argument, "
            "a result, a named constant, a coarray, allocatable, "
            "threadprivate or bound to a name of its own");
        if (ASRUtils::is_pointer(x.m_type)) {
            return;
        }
        require_id(!ASRUtils::is_array(x.m_type) ||
                ASRUtils::is_fixed_size_array(x.m_type),
            "asr.verify.variable.common_block_size",
            var + " is in a common block, so its shape must be constant");
        if (ASRUtils::is_character(*x.m_type)) {
            int64_t length;
            require_id(ASRUtils::extract_value(ASRUtils::expr_value(
                    ASRUtils::get_string_type(x.m_type)->m_len), length),
                "asr.verify.variable.common_block_size",
                var + " is in a common block, so its length must be "
                "constant");
        }
        ASR::ttype_t *element = ASRUtils::type_get_past_array(x.m_type);
        if (ASR::is_a<ASR::StructType_t>(*element)) {
            require_id(x.m_type_declaration != nullptr,
                "asr.verify.variable.common_block_sequence",
                var + " is in a common block, so its derived type must "
                "be declared");
            // An unresolved ExternalSymbol says nothing about the type yet.
            ASR::symbol_t *decl = check_external
                ? ASRUtils::symbol_get_past_external(x.m_type_declaration)
                : x.m_type_declaration;
            require_id(ASR::is_a<ASR::ExternalSymbol_t>(*decl) ||
                    (ASR::is_a<ASR::Struct_t>(*decl) &&
                     (ASR::down_cast<ASR::Struct_t>(decl)->m_is_sequence ||
                      ASR::down_cast<ASR::Struct_t>(decl)->m_abi ==
                        ASR::abiType::BindC)),
                "asr.verify.variable.common_block_sequence",
                var + " is in a common block, so its derived type must "
                "have the SEQUENCE or the BIND(C) attribute");
        }
    }

    void visit_expr(const expr_t &b){
        const ASR::expr_t* expr_tmp = current_expr;
        current_expr = &b;
        BaseWalkVisitor<VerifyVisitor>::visit_expr(b);
        current_expr = expr_tmp;
    }
    
    void visit_ExternalSymbol(const ExternalSymbol_t &x) {
        if (check_external) {
            require(x.m_external != nullptr,
                "ExternalSymbol::m_external cannot be nullptr");
            require(!is_a<ExternalSymbol_t>(*x.m_external),
                "ExternalSymbol::m_external cannot be an ExternalSymbol");
            char *orig_name = symbol_name(x.m_external);
            require(std::string(x.m_original_name) == std::string(orig_name),
                "ExternalSymbol::m_original_name must match external->m_name");
            ASR::Module_t *m = ASRUtils::get_sym_module(x.m_external);
            // A symbol nested in generic or trait scopes of a program can be
            // imported inside that program.
            std::vector<char*> nested_scopes;
            ASR::symbol_t *nested_unit = ASRUtils::nested_symbol_unit(
                x.m_external, nested_scopes);
            ASR::Program_t *program = nested_unit && ASR::is_a<ASR::Program_t>(*nested_unit) &&
                    !nested_scopes.empty() &&
                    ASRUtils::nested_symbol_importable(*nested_unit, x.m_parent_symtab)
                ? ASR::down_cast<ASR::Program_t>(nested_unit) : nullptr;
            ASR::Struct_t* sm = nullptr;
            ASR::Enum_t* em = nullptr;
            ASR::Union_t* um = nullptr;
            ASR::Function_t* fm = nullptr;
            ASR::Trait_t* tm = nullptr;
            ASR::TraitRuntimeContract_t* runtime_contract = nullptr;
            bool is_valid_owner = false;
            is_valid_owner = m != nullptr && ((ASR::symbol_t*) m == ASRUtils::get_asr_owner(x.m_external));
            std::string asr_owner_name = "";
            if( !is_valid_owner ) {
                ASR::symbol_t* asr_owner_sym = ASRUtils::get_asr_owner(x.m_external);
                // A symbol owned by the global scope, such as a program, has
                // no owning symbol at all. Nothing can import it, so reject it
                // here rather than dereferencing the null owner below.
                require_id(asr_owner_sym != nullptr,
                    "asr.verify.external_symbol.owner_is_importable",
                    "ExternalSymbol::m_external '" + std::string(x.m_name) +
                    "' is owned by the global scope, which cannot be imported "
                    "from");
                is_valid_owner = (ASR::is_a<ASR::Struct_t>(*asr_owner_sym) ||
                                  ASR::is_a<ASR::Enum_t>(*asr_owner_sym) ||
                                  ASR::is_a<ASR::Function_t>(*asr_owner_sym) ||
                                  ASR::is_a<ASR::Trait_t>(*asr_owner_sym) ||
                                  ASR::is_a<ASR::TraitRuntimeContract_t>(*asr_owner_sym) ||
                                  ((ASR::is_a<ASR::Template_t>(*asr_owner_sym) ||
                                    ASR::is_a<ASR::TraitErasure_t>(*asr_owner_sym) ||
                                    ASR::is_a<ASR::TraitWitness_t>(*asr_owner_sym) ||
                                    ASR::is_a<ASR::TraitDictionaryContract_t>(*asr_owner_sym) ||
                                    ASR::is_a<ASR::TraitDictionary_t>(*asr_owner_sym) ||
                                    ASR::is_a<ASR::GenericTypeExtension_t>(*asr_owner_sym)) &&
                                    (m || program) && x.n_scope_names > 0) ||
                                  ASR::is_a<ASR::Union_t>(*asr_owner_sym));
                if( ASR::is_a<ASR::Struct_t>(*asr_owner_sym) ) {
                    sm = ASR::down_cast<ASR::Struct_t>(asr_owner_sym);
                    asr_owner_name = sm->m_name;
                } else if( ASR::is_a<ASR::Enum_t>(*asr_owner_sym) ) {
                    em = ASR::down_cast<ASR::Enum_t>(asr_owner_sym);
                    asr_owner_name = em->m_name;
                } else if( ASR::is_a<ASR::Union_t>(*asr_owner_sym) ) {
                    um = ASR::down_cast<ASR::Union_t>(asr_owner_sym);
                    asr_owner_name = um->m_name;
                } else if( ASR::is_a<ASR::Function_t>(*asr_owner_sym) ) {
                    fm = ASR::down_cast<ASR::Function_t>(asr_owner_sym);
                    asr_owner_name = fm->m_name;
                } else if (ASR::is_a<ASR::Trait_t>(*asr_owner_sym)) {
                    tm = ASR::down_cast<ASR::Trait_t>(asr_owner_sym);
                    asr_owner_name = tm->m_name;
                } else if (ASR::is_a<ASR::TraitRuntimeContract_t>(*asr_owner_sym)) {
                    runtime_contract = ASR::down_cast<ASR::TraitRuntimeContract_t>(asr_owner_sym);
                    asr_owner_name = runtime_contract->m_name;
                } else if (ASR::is_a<ASR::Template_t>(*asr_owner_sym) ||
                        ASR::is_a<ASR::TraitErasure_t>(*asr_owner_sym) ||
                        ASR::is_a<ASR::TraitWitness_t>(*asr_owner_sym) ||
                        ASR::is_a<ASR::TraitDictionaryContract_t>(*asr_owner_sym) ||
                        ASR::is_a<ASR::TraitDictionary_t>(*asr_owner_sym) ||
                        ASR::is_a<ASR::GenericTypeExtension_t>(*asr_owner_sym)) {
                    asr_owner_name = ASRUtils::symbol_name(asr_owner_sym);
                }
            } else {
                asr_owner_name = m->m_name;
            }
            std::string x_m_module_name = x.m_module_name;
            if( current_symtab->resolve_symbol(x.m_module_name) ) {
                x_m_module_name = ASRUtils::symbol_name(
                    ASRUtils::symbol_get_past_external(
                        current_symtab->resolve_symbol(x.m_module_name)));
            }
            require(is_valid_owner,
                "ExternalSymbol::m_external '" + std::string(x.m_name) + "' is not in a module or struct type, owner: " +
                x_m_module_name);
            // m_module_name can be either the direct owner or the
            // top-level module when scope_names provides the path.
            bool name_matches = (x_m_module_name == asr_owner_name);
            if (!name_matches && m != nullptr && x.n_scope_names > 0) {
                name_matches = (x_m_module_name == std::string(m->m_name));
            }
            if (!name_matches && program != nullptr && x.n_scope_names > 0) {
                name_matches = (x_m_module_name == std::string(program->m_name));
            }
            // When the direct owner is a Struct, m_module_name refers
            // to the enclosing Module, not the Struct itself. Walk up
            // to the parent Module to verify the match.
            if (!name_matches && sm != nullptr) {
                ASR::symbol_t* struct_parent = ASRUtils::get_asr_owner((ASR::symbol_t*)sm);
                if (struct_parent != nullptr && ASR::is_a<ASR::Module_t>(*struct_parent)) {
                    ASR::Module_t* parent_mod = ASR::down_cast<ASR::Module_t>(struct_parent);
                    if (x_m_module_name == std::string(parent_mod->m_name)) {
                        name_matches = true;
                        m = parent_mod;
                    }
                }
            }
            require(name_matches,
                "ExternalSymbol::m_module_name `" + x_m_module_name
                + "` must match external's module name `" + asr_owner_name + "`");
            ASR::symbol_t *s = nullptr;
            if( m != nullptr && ((ASR::symbol_t*) m == ASRUtils::get_asr_owner(x.m_external)) ) {
                s = m->m_symtab->find_scoped_symbol(x.m_original_name, x.n_scope_names, x.m_scope_names);
            } else if( m != nullptr && x.n_scope_names > 0
                       && x_m_module_name == std::string(m->m_name) ) {
                // m_module_name refers to the top-level module and
                // scope_names encodes the path to the nested owner.
                s = m->m_symtab->find_scoped_symbol(x.m_original_name, x.n_scope_names, x.m_scope_names);
            } else if( program != nullptr && x.n_scope_names > 0
                       && x_m_module_name == std::string(program->m_name) ) {
                s = program->m_symtab->find_scoped_symbol(x.m_original_name,
                    x.n_scope_names, x.m_scope_names);
            } else if( sm ) {
                s = sm->m_symtab->resolve_symbol(std::string(x.m_original_name));
            } else if( em ) {
                s = em->m_symtab->resolve_symbol(std::string(x.m_original_name));
            } else if( fm ) {
                s = fm->m_symtab->resolve_symbol(std::string(x.m_original_name));
            } else if( um ) {
                s = um->m_symtab->resolve_symbol(std::string(x.m_original_name));
            } else if (tm) {
                s = tm->m_symtab->resolve_symbol(std::string(x.m_original_name));
            } else if (runtime_contract) {
                s = runtime_contract->m_symtab->resolve_symbol(std::string(x.m_original_name));
            }
            require(s != nullptr,
                "ExternalSymbol::m_original_name ('"
                + std::string(x.m_original_name)
                + "') + scope_names not found in a module '"
                + asr_owner_name + "'");
            require(s == x.m_external,
                std::string("ExternalSymbol::m_name + scope_names found but not equal to m_external, ") +
                "original_name " + std::string(x.m_original_name) + ".");
        }
    }

    // --------------------------------------------------------
    // nodes that have symbol in their fields:

    void visit_Var(const Var_t &x) {
        require(x.m_v != nullptr,
            "Var_t::m_v cannot be nullptr");
        std::string x_mv_name = ASRUtils::symbol_name(x.m_v);
        ASR::symbol_t *s = x.m_v;
        if (check_external) {
            s = ASRUtils::symbol_get_past_external(x.m_v);
        }

        // Allow any variable that is either external, is not defined in this scope,
        // or is not a function argument (e.g., COMMON variables used as dimension bounds)
        // to pass FunctionType verification.
        // When check_external is false (e.g. during modfile deserialization),
        // s is not dereferenced past ExternalSymbol, so we must also accept
        // ExternalSymbol directly — its target cannot be verified yet.
        if (is_a<ASR::ExternalSymbol_t>(*x.m_v)) {
            non_global_symbol_visited = false;
        } else if (is_a<ASR::Variable_t>(*s) &&
            (_is_return_type_string && !current_symtab->get_symbol(x_mv_name))) {
            non_global_symbol_visited = false;
        } else if (is_a<ASR::Variable_t>(*s) && current_symtab &&
                   ASR::is_a<ASR::symbol_t>(*current_symtab->asr_owner) &&
                   ASR::is_a<ASR::Function_t>(*(ASR::symbol_t*)current_symtab->asr_owner)) {
            // Check if this variable is a function argument — only those should
            // have been replaced by FunctionParam and thus trigger an error
            ASR::Function_t* func = ASR::down_cast2<ASR::Function_t>(current_symtab->asr_owner);
            bool is_arg = false;
            for (size_t i = 0; i < func->n_args; i++) {
                if (ASR::is_a<ASR::Var_t>(*func->m_args[i]) &&
                    ASR::down_cast<ASR::Var_t>(func->m_args[i])->m_v == x.m_v) {
                    is_arg = true;
                    break;
                }
            }
            non_global_symbol_visited = is_arg;
        } else {
            non_global_symbol_visited = true;
        }
        _is_return_type_string = false;

        require(is_a<Variable_t>(*s) || is_a<Function_t>(*s)
                || is_a<ASR::Enum_t>(*s) || is_a<ASR::ExternalSymbol_t>(*s) || is_a<ASR::Struct_t>(*s),
            "Var_t::m_v " + x_mv_name + " does not point to a Variable_t, " \
            "Function_t, or Enum_t (possibly behind ExternalSymbol_t)");
        require(symtab_in_scope(current_symtab, x.m_v),
            "Var::m_v `" + x_mv_name + "` cannot point outside of its symbol table");
        if ( x_mv_name != current_name ) {
            variable_dependencies.push_back(x_mv_name);
        }
        verify_not_host_variable(x);
    }

    // Whether `scope`, or a scope nested in it, declares the type of a frame,
    // which only the nested_vars pass makes (see ASRVerifyOptions::nested_vars).
    static bool declares_frame_type(SymbolTable *scope) {
        if (scope == nullptr) {
            return false;
        }
        for (auto &item: scope->get_scope()) {
            if (ASR::is_a<ASR::ExternalSymbol_t>(*item.second)) {
                continue;
            }
            if (ASRUtils::is_frame_type(item.second)) {
                return true;
            }
            SymbolTable *nested = ASRUtils::symbol_symtab(item.second);
            if (nested != nullptr && declares_frame_type(nested)) {
                return true;
            }
        }
        return false;
    }

    // The procedure or main program whose scope `scope` is, or is nested in
    // through BLOCK, ASSOCIATE and derived type scopes.
    static ASR::symbol_t *enclosing_procedure(SymbolTable *scope) {
        for (; scope != nullptr; scope = scope->parent) {
            if (scope->asr_owner != nullptr &&
                    ASR::is_a<ASR::symbol_t>(*scope->asr_owner)) {
                ASR::symbol_t *owner = ASR::down_cast<ASR::symbol_t>(
                    scope->asr_owner);
                if (ASR::is_a<ASR::Function_t>(*owner) ||
                        ASR::is_a<ASR::Program_t>(*owner)) {
                    return owner;
                }
            }
        }
        return nullptr;
    }

    // See ASRVerifyOptions::nested_vars. An interface body does not access
    // its host: an expression in it is only ever evaluated in the scope
    // that calls through it.
    void verify_not_host_variable(const Var_t &x) {
        if (!ASR::is_a<ASR::Variable_t>(*x.m_v)) {
            return;
        }
        ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(x.m_v);
        // Constants, variables that nested_vars leaves out of the frame and
        // the frame slot of a host, which is static storage that its thunks
        // and the procedures that make procedure values read directly
        if (v->m_storage == ASR::storage_typeType::Parameter ||
                !ASRUtils::is_reached_through_host_frame(*v) ||
                ASRUtils::is_frame_slot(*v)) {
            return;
        }
        ASR::symbol_t *owner = enclosing_procedure(v->m_parent_symtab);
        ASR::symbol_t *here = enclosing_procedure(current_symtab);
        if (owner == nullptr || here == nullptr || owner == here ||
                (ASR::is_a<ASR::Function_t>(*here) &&
                 ASRUtils::get_FunctionType(ASR::down_cast<ASR::Function_t>(
                    here))->m_deftype != ASR::deftypeType::Implementation)) {
            return;
        }
        if (!check_nested_vars &&
                !declares_frame_type(ASRUtils::symbol_symtab(owner))) {
            return;
        }
        // A template is not code: only its instantiations are
        for (SymbolTable *scope = current_symtab; scope != nullptr;
                scope = scope->parent) {
            if (scope->asr_owner != nullptr &&
                    ASR::is_a<ASR::symbol_t>(*scope->asr_owner) &&
                    ASR::is_a<ASR::Template_t>(*ASR::down_cast<ASR::symbol_t>(
                        scope->asr_owner))) {
                return;
            }
        }
        // A procedure defined in another translation unit is lowered there
        for (ASR::symbol_t *p = here; p != nullptr;
                p = enclosing_procedure(ASRUtils::symbol_parent_symtab(p))) {
            if (ASR::is_a<ASR::Function_t>(*p) && ASRUtils::get_FunctionType(
                    ASR::down_cast<ASR::Function_t>(p))->m_abi ==
                        ASR::abiType::ExternalUndefined) {
                return;
            }
        }
        require_id(false, "asr.verify.nested_vars.host_variable",
            "the variable '" + std::string(v->m_name) + "' of '" +
            std::string(ASRUtils::symbol_name(owner)) + "' is referenced "
            "directly by '" + std::string(ASRUtils::symbol_name(here)) +
            "' after the nested_vars pass, instead of through its frame");
    }

    // Whether a procedure takes the frame of its host (see nested_vars): a
    // dummy argument of a frame type.
    static bool takes_frame(ASR::Function_t *f) {
        for (size_t i = 0; i < f->n_args; i++) {
            ASR::ttype_t *t = ASRUtils::expr_type(f->m_args[i]);
            if (t == nullptr || !ASR::is_a<ASR::StructType_t>(*t) ||
                    !ASR::is_a<ASR::Var_t>(*f->m_args[i])) {
                continue;
            }
            ASR::symbol_t *arg = ASR::down_cast<ASR::Var_t>(f->m_args[i])->m_v;
            if (ASR::is_a<ASR::Variable_t>(*arg) && ASRUtils::is_frame_type(
                    ASR::down_cast<ASR::Variable_t>(arg)->m_type_declaration)) {
                return true;
            }
        }
        return false;
    }

    // The calls in a declaration of a host to its internal procedures that
    // take its frame
    class FrameCallInDeclaration: public BaseWalkVisitor<FrameCallInDeclaration> {
    public:
        SymbolTable *host;
        ASR::symbol_t *found = nullptr;

        FrameCallInDeclaration(SymbolTable *host_): host(host_) {}

        void visit_FunctionCall(const FunctionCall_t &x) {
            ASR::symbol_t *f = ASRUtils::symbol_get_past_external(x.m_name);
            if (ASR::is_a<ASR::Function_t>(*f) &&
                    ASRUtils::symbol_parent_symtab(f) == host &&
                    takes_frame(ASR::down_cast<ASR::Function_t>(f))) {
                found = f;
            }
            BaseWalkVisitor<FrameCallInDeclaration>::visit_FunctionCall(x);
        }

        // The interface of a procedure variable is not evaluated by its
        // declaration: a bound or length in it is evaluated by a call
        // through the variable
        void visit_FunctionType(const FunctionType_t &/*x*/) {}
    };

    // See ASRVerifyOptions::nested_vars.
    void verify_no_frame_call_in_declaration(const Variable_t &x) {
        ASR::symbol_t *owner = x.m_parent_symtab->asr_owner != nullptr &&
            ASR::is_a<ASR::symbol_t>(*x.m_parent_symtab->asr_owner)
            ? ASR::down_cast<ASR::symbol_t>(x.m_parent_symtab->asr_owner) : nullptr;
        if (owner == nullptr || !(ASR::is_a<ASR::Function_t>(*owner) ||
                ASR::is_a<ASR::Program_t>(*owner))) {
            return;
        }
        FrameCallInDeclaration calls(x.m_parent_symtab);
        calls.visit_ttype(*x.m_type);
        if (x.m_symbolic_value != nullptr) {
            calls.visit_expr(*x.m_symbolic_value);
        }
        if (x.m_value != nullptr) {
            calls.visit_expr(*x.m_value);
        }
        require_id(calls.found == nullptr,
            "asr.verify.nested_vars.frame_call_in_declaration",
            "the declaration of '" + std::string(x.m_name) + "' calls the "
            "internal procedure '" + (calls.found ? std::string(
                ASRUtils::symbol_name(calls.found)) : std::string()) +
            "', which takes the frame of its host, before the frame is bound");
    }

    // The frame type of `e` when it designates a frame (see nested_vars):
    // the frame object or the frame dummy of a procedure, or a frame slot
    // that points at a frame; nullptr otherwise.
    static ASR::symbol_t *frame_type_of(ASR::expr_t *e) {
        ASR::symbol_t *s = nullptr;
        if (ASR::is_a<ASR::Var_t>(*e)) {
            s = ASR::down_cast<ASR::Var_t>(e)->m_v;
        } else if (ASR::is_a<ASR::StructInstanceMember_t>(*e)) {
            s = ASR::down_cast<ASR::StructInstanceMember_t>(e)->m_m;
        }
        s = s != nullptr ? ASRUtils::symbol_get_past_external(s) : nullptr;
        ASR::ttype_t *t = ASRUtils::expr_type(e);
        if (s == nullptr || !ASR::is_a<ASR::Variable_t>(*s) || t == nullptr ||
                !ASR::is_a<ASR::StructType_t>(*ASRUtils::type_get_past_pointer(t))) {
            return nullptr;
        }
        ASR::symbol_t *decl = ASR::down_cast<ASR::Variable_t>(s)->m_type_declaration;
        return ASRUtils::is_frame_type(decl)
            ? ASRUtils::symbol_get_past_external(decl) : nullptr;
    }

    // A procedure that takes the frame of its host (see nested_vars) is
    // always passed a frame of that type: a call has no other way to give
    // it the variables of the host.
    template <typename T>
    void verify_frame_actuals(const T &x) {
        ASR::symbol_t *s = ASRUtils::symbol_get_past_external(x.m_name);
        if (s == nullptr || !ASR::is_a<ASR::Function_t>(*s) || _inside_template) {
            return;
        }
        ASR::Function_t *fn = ASR::down_cast<ASR::Function_t>(s);
        for (size_t i = 0; i < fn->n_args; i++) {
            if (!ASR::is_a<ASR::Var_t>(*fn->m_args[i])) {
                continue;
            }
            ASR::symbol_t *arg = ASR::down_cast<ASR::Var_t>(fn->m_args[i])->m_v;
            if (!ASR::is_a<ASR::Variable_t>(*arg)) {
                continue;
            }
            ASR::Variable_t *dummy = ASR::down_cast<ASR::Variable_t>(arg);
            if (dummy->m_type == nullptr ||
                    !ASR::is_a<ASR::StructType_t>(*dummy->m_type) ||
                    !ASRUtils::is_frame_type(dummy->m_type_declaration)) {
                continue;
            }
            ASR::symbol_t *type = ASRUtils::symbol_get_past_external(
                dummy->m_type_declaration);
            ASR::expr_t *actual = i < x.n_args ? x.m_args[i].m_value : nullptr;
            // In an interface, a dummy argument is a FunctionParam, whose
            // type is all that tells which dummy it is
            bool frame = actual != nullptr &&
                (ASR::is_a<ASR::FunctionParam_t>(*actual)
                    ? ASRUtils::types_equal(ASRUtils::expr_type(actual),
                        dummy->m_type, nullptr, nullptr, false)
                    : frame_type_of(actual) == type);
            if (!frame) {
                require_id(false, "asr.verify.call.frame_argument",
                    "the call to '" + std::string(fn->m_name) + "' must "
                    "pass a frame of type '" +
                    std::string(ASRUtils::symbol_name(type)) + "' as its "
                    "argument '" + std::string(dummy->m_name) + "'");
            }
        }
    }

    // The statements that use a frame object, also in the BLOCK constructs
    // they enter
    class FrameUse: public BaseWalkVisitor<FrameUse> {
    public:
        ASR::symbol_t *frame;
        bool found = false;

        FrameUse(ASR::symbol_t *frame_): frame(frame_) {}

        void visit_Var(const Var_t &x) {
            found = found || x.m_v == frame;
        }

        void visit_BlockCall(const BlockCall_t &x) {
            if (ASR::is_a<ASR::Block_t>(*x.m_m)) {
                ASR::Block_t *block = ASR::down_cast<ASR::Block_t>(x.m_m);
                for (size_t i = 0; i < block->n_body; i++) {
                    visit_stmt(*block->m_body[i]);
                }
            }
        }
    };

    // Removes the members of `frame` that `body` binds from `unbound`, in
    // order, and reports a use of the frame while one is left. A BLOCK
    // construct that the body enters is part of it.
    void verify_frame_bound(ASR::symbol_t *frame, ASR::stmt_t **body,
            size_t n_body, std::vector<std::string> &unbound) {
        for (size_t i = 0; i < n_body && !unbound.empty(); i++) {
            ASR::stmt_t *stmt = body[i];
            if (ASR::is_a<ASR::BlockCall_t>(*stmt) && ASR::is_a<ASR::Block_t>(
                    *ASR::down_cast<ASR::BlockCall_t>(stmt)->m_m)) {
                ASR::Block_t *block = ASR::down_cast<ASR::Block_t>(
                    ASR::down_cast<ASR::BlockCall_t>(stmt)->m_m);
                verify_frame_bound(frame, block->m_body, block->n_body, unbound);
                continue;
            }
            if (ASR::is_a<ASR::BindReference_t>(*stmt)) {
                ASR::expr_t *ref = ASR::down_cast<ASR::BindReference_t>(
                    stmt)->m_reference;
                if (ASR::is_a<ASR::StructInstanceMember_t>(*ref)) {
                    ASR::StructInstanceMember_t *m =
                        ASR::down_cast<ASR::StructInstanceMember_t>(ref);
                    ASR::Variable_t *member =
                        ASRUtils::get_reference_member(*m);
                    if (member != nullptr && ASR::is_a<ASR::Var_t>(*m->m_v) &&
                            ASR::down_cast<ASR::Var_t>(m->m_v)->m_v == frame) {
                        unbound.erase(std::remove(unbound.begin(),
                            unbound.end(), std::string(member->m_name)),
                            unbound.end());
                        continue;
                    }
                }
            }
            FrameUse use(frame);
            use.visit_stmt(*stmt);
            if (use.found) {
                require_with_loc_id(false, "asr.verify.frame.member_unbound",
                    "the frame '" + std::string(ASRUtils::symbol_name(frame)) +
                    "' is used before its member '" + unbound.front() +
                    "' is bound", stmt->base.loc);
            }
        }
    }

    // The frame object of a host (see nested_vars) is a local object of a
    // frame type. Its host binds each of its reference members at the start
    // of its body, or of a BLOCK construct that its body enters, before the
    // frame is used: passed to a procedure, read through a member or pointed
    // at by a frame slot. A member that is not bound refers to no variable.
    void verify_frames_bound(SymbolTable *scope, ASR::stmt_t **body,
            size_t n_body) {
        for (auto &item: scope->get_scope()) {
            if (!ASR::is_a<ASR::Variable_t>(*item.second)) {
                continue;
            }
            ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(item.second);
            if (v->m_intent != ASR::intentType::Local ||
                    ASRUtils::is_host_associated(*v) || v->m_type == nullptr ||
                    !ASR::is_a<ASR::StructType_t>(*v->m_type) ||
                    !ASRUtils::is_frame_type(v->m_type_declaration)) {
                continue;
            }
            ASR::Struct_t *type = ASR::down_cast<ASR::Struct_t>(
                ASRUtils::symbol_get_past_external(v->m_type_declaration));
            std::vector<std::string> unbound;
            for (size_t i = 0; i < type->n_members; i++) {
                ASR::symbol_t *m = type->m_symtab->get_symbol(type->m_members[i]);
                if (m != nullptr && ASR::is_a<ASR::Variable_t>(*m) &&
                        ASRUtils::is_reference(
                            ASR::down_cast<ASR::Variable_t>(m)->m_type)) {
                    unbound.push_back(type->m_members[i]);
                }
            }
            verify_frame_bound(item.second, body, n_body, unbound);
        }
    }

    template <typename T>
    void verify_association_deallocation(const T &x) {
        for (size_t i = 0; i < x.n_vars; i++) {
            auto *association = ASRUtils::association_variable(x.m_vars[i]);
            require_id(!association || (association->m_intent != intentType::In &&
                    !ASR::is_a<Var_t>(*x.m_vars[i])),
                "asr.verify.association.deallocate",
                "A data association owns no storage and cannot deallocate a read-only subobject");
        }
    }

    void visit_ImplicitDeallocate(const ImplicitDeallocate_t &x) {
        verify_association_deallocation(x);
        // TODO: check that every allocated variable is deallocated.
        verify_trait_deallocation(x, true);
        BaseWalkVisitor::visit_ImplicitDeallocate(x);
    }

    template <typename T>
    void verify_trait_deallocation(const T &x, bool implicit = false) {
        std::vector<expr_t*> owners;
        for (size_t i = 0; i < x.n_vars; i++) {
            auto *association = ASRUtils::association_variable(x.m_vars[i]);
            require_id(!association || (association->m_intent != intentType::In &&
                    !ASR::is_a<Var_t>(*x.m_vars[i])),
                "asr.verify.association.deallocate",
                "A data association owns no storage and cannot deallocate a read-only subobject");
            auto *type = typed_expr_type(x.m_vars[i]);
            if (!type || !ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(type))) continue;
            if (ASRUtils::is_trait_array_owner(type)) {
                require_id(ASRUtils::is_trait_array_owner_designator(x.m_vars[i]) &&
                        ASRUtils::association_is_definable(x.m_vars[i]),
                    "asr.verify.trait_array_owner.deallocate",
                    "A runtime trait array deallocation requires a definable owner variable");
                continue;
            }
            if (ASRUtils::is_trait_pointer(type)) {
                require_id(!implicit,
                    "asr.verify.trait_pointer.explicit_deallocate",
                    "Implicit scope cleanup must not deallocate a runtime trait pointer");
                verify_trait_pointer(x.m_vars[i], x.base.base.loc, true);
                for (auto *previous : owners) {
                    require_id(!ASRUtils::trait_owner_same_slot(previous, x.m_vars[i]),
                        "asr.verify.trait_owner.duplicate_cleanup",
                        "One deallocation cannot destroy the same owner twice");
                }
                owners.push_back(x.m_vars[i]);
                continue;
            }
            verify_trait_owner(x.m_vars[i], x.base.base.loc);
            // A component is released while its definable containing object
            // takes a new value, such as an omitted constructor component.
            require_id(!implicit || ASR::is_a<StructInstanceMember_t>(*x.m_vars[i]) ||
                    (ASR::is_a<Var_t>(*x.m_vars[i]) &&
                     ASRUtils::EXPR2VAR(x.m_vars[i])->m_intent == intentType::Local),
                "asr.verify.trait_owner.caller_lifetime",
                "Implicit scope cleanup must not destroy a caller-owned dummy slot or result");
            for (auto *previous : owners) {
                require_id(!ASRUtils::trait_owner_same_slot(previous, x.m_vars[i]),
                    "asr.verify.trait_owner.duplicate_cleanup",
                    "One deallocation cannot destroy the same owner twice");
            }
            owners.push_back(x.m_vars[i]);
        }
    }

    void check_var_external(const ASR::expr_t &x) {
        if (ASR::is_a<ASR::Var_t>(x)) {
            ASR::symbol_t *s = ((ASR::Var_t*)&x)->m_v;
            if (ASR::is_a<ASR::ExternalSymbol_t>(*s)) {
                ASR::ExternalSymbol_t *e = ASR::down_cast<ASR::ExternalSymbol_t>(s);
                ASRUtils::require_impl(e->m_external, "m_external cannot be null here",
                        x.base.loc, diagnostics);
            }
        }
    }

    template <typename T>
    void handle_ArrayItemSection(const T &x) {
        visit_expr(*x.m_v);
        for (size_t i=0; i<x.n_args; i++) {
            if( x.m_args[i].m_step != nullptr ) {
                require_with_loc(x.m_args[i].m_left != nullptr &&
                                 x.m_args[i].m_right != nullptr,
                    "Sliced dimension should always have lower and "
                    "upper bounds present.", x.base.base.loc);
            }
            visit_array_index(x.m_args[i]);
        }
        require(x.m_type != nullptr,
            "ArrayItemSection::m_type cannot be nullptr");
        visit_ttype(*x.m_type);
        if (check_external) {
            check_var_external(*x.m_v);
            int n_dims = ASRUtils::extract_n_dims_from_ttype(
                    ASRUtils::expr_type(x.m_v));
            if (ASR::is_a<ASR::String_t>(*x.m_type) && n_dims == 0) {
                // TODO: This seems like a bug, we should not use ArrayItem with
                // strings but StringItem. For now we ignore it, but we should
                // fix it
            } else {
                require(n_dims > 0,
                    "The variable in ArrayItem must be an array, not a scalar");
            }
        }
        if (x.m_value) {
            visit_expr(*x.m_value);
        }
    }

    void visit_ArrayItem(const ArrayItem_t &x) {
        if (x.m_type != nullptr) {
            require_id(!ASRUtils::is_allocatable(x.m_type) &&
                !ASRUtils::is_pointer(x.m_type),
                "asr.verify.array_item.allocatable_or_pointer",
                "ArrayItem::m_type must not be Allocatable or Pointer");
        }
        require_id(!x.m_in_bounds || !ASRUtils::is_array(x.m_type),
            "asr.verify.array_item.in_bounds_array",
            "only a reference to a single element can be known to be in bounds");
        if( check_external ) {
            // Selecting an element of an array component of an array, as in
            // `w%u(2)`, reads one element of the component out of every
            // element of the base, so the reference is an array shaped like
            // that base even though every subscript is scalar.
            ASR::expr_t *shape_base = ASRUtils::struct_base_lending_shape(
                const_cast<ArrayItem_t*>(&x));
            if( ASRUtils::is_array_indexed_with_array_indices(x.m_args, x.n_args) ) {
                require(ASRUtils::is_array(x.m_type),
                    "ArrayItem::m_type with array indices must be an array.")
            } else if( shape_base != nullptr ) {
                size_t base_rank = ASRUtils::extract_n_dims_from_ttype(
                    ASRUtils::expr_type(shape_base));
                require_id(ASRUtils::is_array(x.m_type),
                    "asr.verify.array_item.array_base",
                    "selecting an element of a component of an array is an "
                    "array, but its type is not an array");
                if (ASRUtils::is_array(x.m_type)) {
                    require_id(
                        (size_t) ASRUtils::extract_n_dims_from_ttype(x.m_type)
                            == base_rank,
                        "asr.verify.array_item.array_base_rank",
                        "selecting an element of a component of an array of "
                        "rank " + std::to_string(base_rank) + " has rank " +
                        std::to_string(
                            ASRUtils::extract_n_dims_from_ttype(x.m_type)));
                }
            } else {
                require(!ASRUtils::is_array(x.m_type),
                    "ArrayItem::m_type cannot be array.")
            }
        }
        // An ArrayItem carries the type of the element it selects, and the
        // backend stores through a pointer derived from that type. If it
        // disagrees with the array's own element type the store is malformed
        // and LLVM rejects the module it produces.
        ASR::ttype_t *array_type = typed_expr_type(x.m_v);
        if (!diagnostics.has_error() && array_type != nullptr
                && x.m_type != nullptr) {
            ASR::ttype_t *element = ASRUtils::type_get_past_array(
                ASRUtils::type_get_past_allocatable_pointer(array_type));
            ASR::ttype_t *declared = ASRUtils::type_get_past_array(
                ASRUtils::type_get_past_allocatable_pointer(x.m_type));
            if (!is_struct_like_type(element) && !is_procedure_type(element)
                    && !is_struct_like_type(declared)
                    && !is_procedure_type(declared)) {
                require_id(
                    ASRUtils::check_equal_type(
                        element, declared, nullptr, nullptr),
                    "asr.verify.array_item.type_matches_element",
                    "ArrayItem type " + ASRUtils::get_type_code(declared) +
                        " does not match array element type " +
                        ASRUtils::get_type_code(element));
            }
        }
        handle_ArrayItemSection(x);
    }

    void visit_CoarrayRef(const CoarrayRef_t &x) {
        if (check_external) {
            for (size_t i = 0; i < x.n_coindices; i++) {
                ASR::coarray_index_t ci = x.m_coindices[i];
                if (ci.m_star == ASR::codimension_typeType::CodimensionStar) {
                    require(ci.m_index == nullptr, "coarray_index_t with star must have nullptr index");
                    require(i == x.n_coindices-1, "coarray_index_t with star may only appear in the final codimension");
                } else {
                    require(ci.m_index != nullptr, "coarray_index_t without star must have a valid index");
                }
            }
        }
        BaseWalkVisitor<VerifyVisitor>::visit_CoarrayRef(x);
    }

    void visit_ArrayReshape(const ArrayReshape_t& x) {
        if (x.m_result) {
            ASR::ttype_t* result_type = ASRUtils::expr_type(x.m_result);
            require_id(x.m_value == nullptr && x.m_pad == nullptr,
                "asr.verify.reshape.runtime_result",
                "RESHAPE scratch storage requires a runtime value without PAD");
            require_id(ASR::is_a<ASR::Var_t>(*x.m_result) &&
                    ASRUtils::is_allocatable(result_type) &&
                    ASRUtils::is_array(result_type) &&
                    ASRUtils::extract_physical_type(result_type) ==
                        ASR::array_physical_typeType::DescriptorArray,
                "asr.verify.reshape.result_storage",
                "RESHAPE scratch storage must be an allocatable descriptor array variable");
            ASR::symbol_t* result_symbol = ASR::down_cast<ASR::Var_t>(x.m_result)->m_v;
            require_id(ASRUtils::EXPR2VAR(x.m_result)->m_intent == ASR::intentType::Local &&
                    !ASRUtils::expr_references_symbol(x.m_array, result_symbol),
                "asr.verify.reshape.independent_result",
                "RESHAPE scratch storage must be local and independent of the source");
            require_id(ASRUtils::extract_n_dims_from_ttype(result_type) ==
                    ASRUtils::extract_n_dims_from_ttype(x.m_type) &&
                    ASRUtils::check_equal_type(ASRUtils::extract_type(result_type),
                        ASRUtils::extract_type(x.m_type), x.m_result,
                        const_cast<ASR::expr_t*>(&x.base)),
                "asr.verify.reshape.result_type",
                "RESHAPE scratch storage must have the result's rank and element type");
            require_id(ASRUtils::is_integer(*x.m_type) || ASRUtils::is_real(*x.m_type) ||
                    ASRUtils::is_complex(*x.m_type) || ASRUtils::is_logical(*x.m_type),
                "asr.verify.reshape.result_elements",
                "RESHAPE scratch storage requires numeric or logical elements");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_ArrayReshape(x);
    }

    void visit_ArraySize(const ArraySize_t& x) {
        if (check_external) {
            require(ASRUtils::is_array(ASRUtils::expr_type(x.m_v)),
                "ArraySize::m_v must be an array");
        }
        verify_dimension_argument("ArraySize", x.m_v, x.m_dim,
            x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_ArraySize(x);
    }

    void visit_DebugCheckArrayBounds(const ASR::DebugCheckArrayBounds_t& x) {
        if (check_external) {
            require(ASRUtils::is_array(ASRUtils::expr_type(x.m_target)), "DebugCheckArrayBounds::m_target must have an Array type");

            require(x.n_components > 0, "DebugCheckArrayBounds::n_components should be greater than 0");
            require(!x.m_scalar_rhs || x.n_checks == 0,
                "DebugCheckArrayBounds with scalar_rhs must not have extent checks");
            for (size_t i = 0; i < x.n_components; i++) {
                require(ASR::is_a<ASR::Var_t>(*x.m_components[i]) ||
                        ASR::is_a<ASR::ArrayPhysicalCast_t>(*x.m_components[i]) ||
                        ASR::is_a<ASR::StructInstanceMember_t>(*x.m_components[i]) ||
                        ASR::is_a<ASR::BitCast_t>(*x.m_components[i]) ||
                        ASR::is_a<ASR::ArrayConstant_t>(*x.m_components[i]) ||
                        ASR::is_a<ASR::ArrayConstructor_t>(*x.m_components[i]) ||
                        (ASR::is_a<ASR::ArraySection_t>(*x.m_components[i]) &&
                         !ASRUtils::is_array_indexed_with_array_indices(
                            ASR::down_cast<ASR::ArraySection_t>(x.m_components[i]))),
                        "DebugCheckArrayBounds::m_components element must be Var, ArrayPhysicalCast, StructInstanceMember, BitCast, ArrayConstant, ArrayConstructor, or ArraySection without vector subscripts");
                if (ASR::is_a<ASR::ArrayConstructor_t>(*x.m_components[i])) {
                    ASR::dimension_t* m_dims = nullptr;
                    size_t n_dims = ASRUtils::extract_dimensions_from_ttype(
                        ASRUtils::expr_type(x.m_components[i]), m_dims);
                    require(n_dims == 1 && m_dims[0].m_length != nullptr &&
                        ASRUtils::is_integer(*ASRUtils::expr_type(m_dims[0].m_length)) &&
                        ASRUtils::extract_kind_from_ttype_t(
                            ASRUtils::expr_type(m_dims[0].m_length)) == 4,
                        "DebugCheckArrayBounds::m_components ArrayConstructor must have its integer(4) size in its type");
                }

                require(ASRUtils::is_array(ASRUtils::expr_type(x.m_components[i])), "DebugCheckArrayBounds::m_components element must have an Array type");
            }
            for (size_t i = 0; i < x.n_checks; i++) {
                const ASR::array_extent_check_t &check = x.m_checks[i];
                bool arrays_exist = 0 <= check.m_left && check.m_left < check.m_right &&
                    check.m_right <= (int64_t) x.n_components;
                require_id(arrays_exist,
                    "asr.verify.debug_check_array_bounds.check_arrays",
                    "a shape check must compare the target or an operand with a later operand");
                if (!arrays_exist) {
                    continue;
                }
                ASR::expr_t* left = check.m_left == 0 ? x.m_target
                    : x.m_components[check.m_left - 1];
                ASR::expr_t* right = x.m_components[check.m_right - 1];
                int64_t rank = std::min(
                    ASRUtils::extract_n_dims_from_ttype(ASRUtils::expr_type(left)),
                    ASRUtils::extract_n_dims_from_ttype(ASRUtils::expr_type(right)));
                require_id(1 <= check.m_dim && check.m_dim <= rank,
                    "asr.verify.debug_check_array_bounds.check_dimension",
                    "a shape check must compare a dimension of both arrays");
                for (ASR::expr_t* extent : {check.m_left_extent, check.m_right_extent}) {
                    ASR::ttype_t* extent_type = ASRUtils::expr_type(extent);
                    require_with_loc_id(ASRUtils::is_integer(*extent_type) &&
                        !ASRUtils::is_array(extent_type) &&
                        ASRUtils::extract_kind_from_ttype_t(extent_type) == 4,
                        "asr.verify.debug_check_array_bounds.check_extent_type",
                        "the extents a shape check compares must be scalar integer(4)",
                        extent->base.loc);
                }
            }
        }
        BaseWalkVisitor<VerifyVisitor>::visit_DebugCheckArrayBounds(x);
    }

    void visit_ArraySection(const ArraySection_t &x) {
        require(
            ASR::is_a<ASR::Array_t>(*x.m_type),
            "ArrayItemSection::m_type can only be an Array"
        );
        handle_ArrayItemSection(x);
    }

    // Get the Struct symbol from a dt expression (for method calls).
    // Returns nullptr if the struct cannot be determined.
    ASR::symbol_t* get_struct_from_dt_expr(ASR::expr_t* dt) {
        ASR::ttype_t* dt_type = ASRUtils::expr_type(dt);
        dt_type = ASRUtils::type_get_past_pointer(dt_type);
        dt_type = ASRUtils::type_get_past_allocatable(dt_type);
        if (ASR::is_a<ASR::Array_t>(*dt_type)) {
            dt_type = ASR::down_cast<ASR::Array_t>(dt_type)->m_type;
        }
        if (!ASR::is_a<ASR::StructType_t>(*dt_type)) {
            return nullptr;
        }
        // StructType doesn't directly reference the Struct symbol.
        // Get it from the variable's type_declaration.
        if (ASR::is_a<ASR::Var_t>(*dt)) {
            ASR::symbol_t* v = ASR::down_cast<ASR::Var_t>(dt)->m_v;
            v = ASRUtils::symbol_get_past_external(v);
            if (ASR::is_a<ASR::Variable_t>(*v)) {
                ASR::symbol_t* decl = ASR::down_cast<ASR::Variable_t>(v)->m_type_declaration;
                if (decl) return ASRUtils::symbol_get_past_external(decl);
            }
        } else if (ASR::is_a<ASR::StructInstanceMember_t>(*dt)) {
            ASR::StructInstanceMember_t* sim = ASR::down_cast<ASR::StructInstanceMember_t>(dt);
            ASR::symbol_t* m = ASRUtils::symbol_get_past_external(sim->m_m);
            if (ASR::is_a<ASR::Variable_t>(*m)) {
                ASR::symbol_t* decl = ASR::down_cast<ASR::Variable_t>(m)->m_type_declaration;
                if (decl) return ASRUtils::symbol_get_past_external(decl);
            }
        }
        return nullptr;
    }

    // Check if method_name exists in the struct's symtab (walking parent chain).
    bool struct_has_member(ASR::Struct_t* struct_type, const std::string& method_name) {
        ASR::Struct_t* current = struct_type;
        std::set<ASR::Struct_t*> seen;
        while (current) {
            if (!seen.insert(current).second) {
                break;
            }
            if (current->m_symtab->get_symbol(method_name) != nullptr) {
                return true;
            }
            if (current->m_parent) {
                ASR::symbol_t* parent = ASRUtils::symbol_get_past_external(current->m_parent);
                if (ASR::is_a<ASR::Struct_t>(*parent)) {
                    current = ASR::down_cast<ASR::Struct_t>(parent);
                } else {
                    break;
                }
            } else {
                break;
            }
        }
        return false;
    }

    // True when `candidate` is `ancestor` or extends it.
    static bool struct_is_or_extends(ASR::Struct_t *candidate,
            ASR::Struct_t *ancestor) {
        std::set<ASR::Struct_t*> seen;
        while (candidate != nullptr) {
            if (candidate == ancestor) return true;
            if (!seen.insert(candidate).second) return false;
            ASR::symbol_t *parent = candidate->m_parent == nullptr ? nullptr
                : ASRUtils::symbol_get_past_external(candidate->m_parent);
            candidate = (parent != nullptr && ASR::is_a<ASR::Struct_t>(*parent))
                ? ASR::down_cast<ASR::Struct_t>(parent) : nullptr;
        }
        return false;
    }

    // The derived type an expression was declared with, or nullptr when it
    // was not declared with one.
    static ASR::Struct_t* declared_struct(ASR::expr_t *e) {
        if (e == nullptr) return nullptr;
        ASR::symbol_t *sym = nullptr;
        if (ASR::is_a<ASR::Var_t>(*e)) {
            sym = ASR::down_cast<ASR::Var_t>(e)->m_v;
        } else if (ASR::is_a<ASR::StructInstanceMember_t>(*e)) {
            sym = ASR::down_cast<ASR::StructInstanceMember_t>(e)->m_m;
        }
        if (sym == nullptr) return nullptr;
        sym = ASRUtils::symbol_get_past_external(sym);
        if (sym == nullptr || !ASR::is_a<ASR::Variable_t>(*sym)) return nullptr;
        ASR::symbol_t *decl =
            ASR::down_cast<ASR::Variable_t>(sym)->m_type_declaration;
        if (decl == nullptr) return nullptr;
        decl = ASRUtils::symbol_get_past_external(decl);
        if (decl == nullptr || !ASR::is_a<ASR::Struct_t>(*decl)) return nullptr;
        return ASR::down_cast<ASR::Struct_t>(decl);
    }

    // A dynamic type is reachable through a declared one only if it is that
    // type or extends it. Unknown on either side means no opinion.
    bool dynamic_type_is_compatible(ASR::symbol_t *dynamic,
            ASR::expr_t *declared_by) {
        if (!check_external || dynamic == nullptr) return true;
        ASR::symbol_t *sym = ASRUtils::symbol_get_past_external(dynamic);
        if (sym == nullptr || !ASR::is_a<ASR::Struct_t>(*sym)) return true;
        ASR::Struct_t *declared = declared_struct(declared_by);
        if (declared == nullptr) return true;
        // An unlimited polymorphic entity may hold any type at all, so no
        // guard or dynamic type is out of reach through it.
        if (declares_unlimited_polymorphic(declared)) return true;
        return struct_is_or_extends(
            ASR::down_cast<ASR::Struct_t>(sym), declared);
    }

    // Verify that the method being called is actually a member of the struct
    // that dt points to.
    template <typename T>
    void verify_dt_member(const T& x) {
        ASR::symbol_t* struct_sym = get_struct_from_dt_expr(x.m_dt);
        if (!struct_sym) return;
        if (!ASR::is_a<ASR::Struct_t>(*struct_sym)) return;
        ASR::Struct_t* struct_type = ASR::down_cast<ASR::Struct_t>(struct_sym);

        // Get the method name as it appears in the struct's symtab.
        // x.m_name may be an ExternalSymbol; we need the original name
        // in the struct's scope.
        std::string method_name;
        if (ASR::is_a<ASR::ExternalSymbol_t>(*x.m_name)) {
            ASR::ExternalSymbol_t* ext = ASR::down_cast<ASR::ExternalSymbol_t>(x.m_name);
            method_name = ext->m_original_name;
        } else {
            method_name = ASRUtils::symbol_name(x.m_name);
        }

        require(struct_has_member(struct_type, method_name),
            "Method '" + method_name + "' not found in struct '" +
            std::string(struct_type->m_name) + "' (or its parents).");
    }

    // A component reference names a component of the type it is read from.
    // One that names a component of some other type sends the backend
    // looking for a field the type does not have.
    void visit_StructInstanceMember(const StructInstanceMember_t &x) {
        BaseWalkVisitor<VerifyVisitor>::visit_StructInstanceMember(x);
        if (x.m_m == nullptr || x.m_v == nullptr || diagnostics.has_error()) {
            return;
        }
        verify_struct_member_shape(x);
        verify_reference_designator(x);
        if (!check_external || diagnostics.has_error()) {
            return;
        }
        ASR::symbol_t *struct_sym = get_struct_from_dt_expr(x.m_v);
        if (struct_sym == nullptr || !ASR::is_a<ASR::Struct_t>(*struct_sym)) {
            return;
        }
        std::string member_name = ASR::is_a<ASR::ExternalSymbol_t>(*x.m_m)
            ? std::string(ASR::down_cast<ASR::ExternalSymbol_t>(
                  x.m_m)->m_original_name)
            : std::string(ASRUtils::symbol_name(x.m_m));
        ASR::Struct_t *struct_type = ASR::down_cast<ASR::Struct_t>(struct_sym);
        ASR::symbol_t *resolved_m = ASRUtils::symbol_get_past_external(x.m_m);
        bool belongs_to_struct = false;
        if (resolved_m != nullptr) {
            if (ASR::is_a<ASR::Struct_t>(*resolved_m)) {
                // An extended type has an implicit parent component named
                // after the type it extends, and that component is the parent
                // type's symbol rather than an entry in this type's scope.
                ASR::Struct_t *parent_struct =
                    ASR::down_cast<ASR::Struct_t>(resolved_m);
                belongs_to_struct = parent_struct != struct_type &&
                    struct_is_or_extends(struct_type, parent_struct);
            } else {
                ASR::symbol_t *m_owner = ASRUtils::get_asr_owner(resolved_m);
                belongs_to_struct = m_owner != nullptr &&
                    ASR::is_a<ASR::Struct_t>(*m_owner) &&
                    struct_is_or_extends(
                        struct_type, ASR::down_cast<ASR::Struct_t>(m_owner));
            }
        }
        require_id(belongs_to_struct,
            "asr.verify.struct_member.belongs_to_struct",
            "'" + std::string(struct_type->m_name) +
            "' has no member named '" + member_name + "'");
    }

    // A member of Reference type designates the variable it refers to, which
    // has the referenced type, and a frame is never an array.
    void verify_reference_designator(const StructInstanceMember_t &x) {
        ASR::Variable_t *member = ASRUtils::get_reference_member(x);
        if (member == nullptr || x.m_type == nullptr) {
            return;
        }
        require_id(!ASRUtils::is_array(ASRUtils::expr_type(x.m_v)),
            "asr.verify.reference.scalar_base",
            "the reference member '" + std::string(member->m_name) +
            "' cannot be read from an array");
        ASR::ttype_t *referenced =
            ASR::down_cast<ASR::Reference_t>(member->m_type)->m_type;
        require_id(same_variable_type(x.m_type, referenced, nullptr, nullptr),
            "asr.verify.reference.designator_type",
            "the reference member '" + std::string(member->m_name) +
            "' designates a variable of type " +
            ASRUtils::type_to_str_python_symbol(referenced, nullptr) +
            ", but its type is " + ASRUtils::type_to_str_python_symbol(x.m_type, nullptr));
    }

    // Reading a scalar component of an array base yields an array of the
    // base's shape. A reference left with the component's scalar declared
    // type is malformed ASR that survives semantics and only fails much
    // later, deep inside a pass or the backend (issue #13296).
    void verify_struct_member_shape(const StructInstanceMember_t &x) {
        ASR::symbol_t *member_sym = ASRUtils::symbol_get_past_external(x.m_m);
        if (member_sym == nullptr || !ASR::is_a<ASR::Variable_t>(*member_sym)) {
            return;
        }
        ASR::ttype_t *member_type =
            ASR::down_cast<ASR::Variable_t>(member_sym)->m_type;
        ASR::ttype_t *base_type = ASRUtils::expr_type(x.m_v);
        if (member_type == nullptr || base_type == nullptr ||
                x.m_type == nullptr) {
            return;
        }
        if (!ASRUtils::is_array(base_type) || ASRUtils::is_array(member_type)) {
            return;
        }
        // A `pointer` or `allocatable` component read from an array base
        // denotes an array of indirections, which this type representation
        // cannot express. Fortran forbids such a reference (C919) and
        // LFortran does not diagnose it yet, so the scalar declared type is
        // what survives semantics. Do not claim it is malformed until there
        // is a type that could replace it.
        if (ASR::is_a<ASR::Allocatable_t>(*member_type) ||
                ASR::is_a<ASR::Pointer_t>(*member_type)) {
            return;
        }
        // A zero-size base has no element to read, so the reference denotes
        // nothing and its shape is not observable. A scalar structure
        // constructor for such a component is deliberately left unspread
        // for that reason, which leaves the component's own scalar type in
        // place. That is degenerate, not malformed.
        if (ASRUtils::get_fixed_size_of_array(base_type) == 0) {
            return;
        }
        require_id(ASRUtils::is_array(x.m_type),
            "asr.verify.struct_member.array_base",
            "reading component '" + std::string(ASRUtils::symbol_name(x.m_m)) +
            "' of an array is an array, but its type is not an array");
        if (!ASRUtils::is_array(x.m_type)) {
            return;
        }
        require_id(ASRUtils::extract_n_dims_from_ttype(x.m_type) ==
                ASRUtils::extract_n_dims_from_ttype(base_type),
            "asr.verify.struct_member.array_base_rank",
            "reading component '" + std::string(ASRUtils::symbol_name(x.m_m)) +
            "' of an array of rank " +
            std::to_string(ASRUtils::extract_n_dims_from_ttype(base_type)) +
            " has rank " +
            std::to_string(ASRUtils::extract_n_dims_from_ttype(x.m_type)));
    }

    static ASR::FunctionType_t* as_procedure_type(ASR::ttype_t *t) {
        if (t == nullptr) return nullptr;
        ASR::ttype_t *t2 = ASRUtils::type_get_past_array(
            ASRUtils::type_get_past_allocatable_pointer(t));
        if (!ASR::is_a<ASR::FunctionType_t>(*t2)) return nullptr;
        return ASR::down_cast<ASR::FunctionType_t>(t2);
    }

    // A dummy procedure declares the interface the caller must satisfy. The
    // actual procedure is called through that interface, so a disagreement
    // is an indirect call with the wrong signature -- the one thing a
    // dummy procedure exists to rule out.
    void verify_procedure_interface(ASR::ttype_t *actual_type,
            ASR::ttype_t *formal_type, const std::string &which,
            const Location &loc) {
        ASR::FunctionType_t *actual = as_procedure_type(actual_type);
        ASR::FunctionType_t *formal = as_procedure_type(formal_type);
        if (actual == nullptr || formal == nullptr) return;
        // An ImplicitInterface declaration constrains nothing: its argument
        // list is unknown. `procedure()` and `procedure(), pointer` still
        // have empty arg_types and deftype Interface, so they also skip until
        // they have their own ASR state. A genuine zero-argument Interface
        // shares that empty shape and still skips for the same reason.
        auto unconstrained = [](ASR::FunctionType_t *t) {
            return t->m_deftype == ASR::deftypeType::ImplicitInterface
                || t->n_arg_types == 0;
        };
        if (unconstrained(actual) || unconstrained(formal)) return;
        require_with_loc_id(
            (actual->m_return_var_type == nullptr) ==
                (formal->m_return_var_type == nullptr),
            "asr.verify.call.procedure_argument_matches_formal",
            which + " must be a " + std::string(
                formal->m_return_var_type == nullptr
                    ? "subroutine" : "function"),
            loc);
        require_with_loc_id(actual->n_arg_types == formal->n_arg_types,
            "asr.verify.call.procedure_argument_matches_formal",
            which + " must take " + std::to_string(formal->n_arg_types) +
            " arguments, not " + std::to_string(actual->n_arg_types), loc);
        for (size_t i = 0; i < actual->n_arg_types; i++) {
            ASR::ttype_t *a = actual->m_arg_types[i];
            ASR::ttype_t *f = formal->m_arg_types[i];
            if (is_struct_like_type(a) || is_struct_like_type(f) ||
                    is_procedure_type(a) || is_procedure_type(f)) {
                continue;
            }
            require_with_loc_id(
                ASRUtils::check_equal_type(a, f, nullptr, nullptr),
                "asr.verify.call.procedure_argument_matches_formal",
                which + " argument " + std::to_string(i + 1) +
                " must have type " + ASRUtils::get_type_code(f) + ", not " +
                ASRUtils::get_type_code(a), loc);
        }
        if (actual->m_return_var_type != nullptr &&
                formal->m_return_var_type != nullptr &&
                !is_struct_like_type(actual->m_return_var_type) &&
                !is_struct_like_type(formal->m_return_var_type)) {
            require_with_loc_id(
                ASRUtils::check_equal_type(actual->m_return_var_type,
                    formal->m_return_var_type, nullptr, nullptr),
                "asr.verify.call.procedure_argument_matches_formal",
                which + " must return " +
                ASRUtils::get_type_code(formal->m_return_var_type) +
                ", not " +
                ASRUtils::get_type_code(actual->m_return_var_type), loc);
        }
    }

    // True if the call `x` is made through a procedure value: `m_dt` is that
    // procedure (e.g. the procedure pointer component `a(i)%f`) cast to the
    // interface `m_name`, not a passed object.
    template <typename T>
    bool is_call_through_procedure_value(const T& x) {
        if (x.m_dt == nullptr || !ASR::is_a<ASR::FunctionPointerCast_t>(*x.m_dt)) {
            return false;
        }
        require(ASR::down_cast<ASR::FunctionPointerCast_t>(x.m_dt)->m_to == x.m_name,
            "A call whose dt is a FunctionPointerCast must name the interface "
            "the cast is to");
        return true;
    }

    template <typename T>
    void verify_args(const T& x) {
        ASR::symbol_t* func_sym = ASRUtils::symbol_get_past_external(x.m_name);
        ASR::Function_t* func = nullptr;
        bool is_method = (x.m_dt != nullptr) && !is_call_through_procedure_value(x);
        bool nopass = false;
        if (func_sym && ASR::is_a<ASR::StructMethodDeclaration_t>(*func_sym)) {
            ASR::StructMethodDeclaration_t* method = ASR::down_cast<ASR::StructMethodDeclaration_t>(func_sym);
            require(is_method,
                "StructMethodDeclaration '" + std::string(method->m_name) +
                "' called without dt (not as a method).");
            ASR::symbol_t *proc = check_external
                ? ASRUtils::symbol_get_past_external(method->m_proc) : method->m_proc;
            if (proc && ASR::is_a<ASR::Function_t>(*proc)) {
                func = ASR::down_cast<ASR::Function_t>(proc);
                nopass = method->m_is_nopass;
                size_t self = ASRUtils::passed_object_index(*method, func);
                if (!nopass && self < func->n_args && self < x.n_args &&
                        x.m_args[self].m_value) {
                    auto *formal = ASRUtils::expr_to_variable_or_null(func->m_args[self]);
                    auto *type_symbol = formal ? ASRUtils::symbol_get_past_external(
                        formal->m_type_declaration) : nullptr;
                    if (formal && type_symbol && ASR::is_a<Struct_t>(*type_symbol) &&
                            ASR::down_cast<Struct_t>(type_symbol)->m_is_sealed &&
                            ASR::is_a<StructType_t>(*formal->m_type) &&
                            !ASRUtils::is_class_type(formal->m_type)) {
                        auto *actual_type = typed_expr_type(x.m_args[self].m_value);
                        require_id(actual_type &&
                                !ASRUtils::is_class_type(ASRUtils::extract_type(actual_type)),
                            "asr.verify.call.sealed_receiver",
                            "A sealed nonpolymorphic passed object requires an explicit concrete view");
                    }
                }
            }
        } else if (func_sym && ASR::is_a<ASR::Function_t>(*func_sym)) {
            func = ASR::down_cast<ASR::Function_t>(func_sym);
        } else if (func_sym && ASR::is_a<ASR::Variable_t>(*func_sym)) {
            ASR::Variable_t* var = ASR::down_cast<ASR::Variable_t>(func_sym);
            if (var->m_type_declaration) {
                auto *interface_symbol = ASRUtils::symbol_get_past_external(var->m_type_declaration);
                // Module loading verifies local structure before resolving imports.
                if (check_external || interface_symbol) {
                    require_id(interface_symbol && ASR::is_a<Function_t>(*interface_symbol),
                        "asr.verify.call.procedure_interface",
                        "A procedure variable call requires a declared function interface");
                    auto *declared = ASR::down_cast<Function_t>(interface_symbol);
                    if (!ASRUtils::is_bare_implicit_interface(*declared)) func = declared;
                }
            }
            if (is_method) {
                require(var->m_pass_attr != ASR::pass_attrType::NotMethod,
                    "Call with dt!=nullptr targets Variable '" +
                    std::string(var->m_name) +
                    "' with pass_attr=NotMethod.");
                nopass = (var->m_pass_attr == ASR::pass_attrType::NoPass);
            } else {
                require(var->m_pass_attr == ASR::pass_attrType::NotMethod,
                    "Variable '" + std::string(var->m_name) +
                    "' with pass_attr=Pass/NoPass called without dt (not as a method).");
            }
        }

        // Verify that a method call's target is actually a member of the
        // struct that dt points to.
        if (is_method && check_external) {
            verify_dt_member(x);
        }

        // Verify self argument is explicit for method calls with PASS
        if (is_method && !nopass && func) {
            size_t pass_idx = ASRUtils::get_pass_arg_index(x.m_name);
            require(x.n_args > pass_idx && x.m_args[pass_idx].m_value != nullptr,
                "Method call with PASS must supply its passed-object argument.");
        }

        // A binding of a generic ancestor called through an object of an
        // extending definition takes the ancestor's parameters as the
        // definition's type arguments give them (TD-45).
        std::optional<Allocator> inherited_al;
        ASRUtils::GenericTypeArguments inherited;
        if (func && is_method && ASRUtils::generic_type_package(
                ASRUtils::get_asr_owner(&func->base))) {
            inherited_al.emplace(1024);
            inherited = ASRUtils::generic_inherited_call_arguments(x.m_dt, &func->base);
        }
        if (func) {
            require(x.n_args <= func->n_args,
                "More actual arguments than formal arguments in call. "
                "call n_args=" + std::to_string(x.n_args) +
                " func n_args=" + std::to_string(func->n_args) +
                " func=" + std::string(func->m_name));

            for (size_t i = 0; i < x.n_args; i++) {
                require(i < func->n_args,
                    "More actual arguments than formal arguments in call.");
                require(ASR::is_a<ASR::Var_t>(*func->m_args[i]),
                    "Function argument must be a Var.");
                ASR::symbol_t* arg_sym = ASR::down_cast<ASR::Var_t>(func->m_args[i])->m_v;
                if (!ASR::is_a<ASR::Variable_t>(*arg_sym)) {
                    continue;
                }
                ASR::Variable_t* callee_param = ASR::down_cast<ASR::Variable_t>(arg_sym);
                auto *actual = x.m_args[i].m_value;
                auto *association = ASRUtils::association_variable(actual);
                require_id(!association || association->m_intent != intentType::In ||
                        (callee_param->m_intent != intentType::Out &&
                         callee_param->m_intent != intentType::InOut),
                    "asr.verify.association.definable",
                    "A read-only data association cannot be a defining actual argument");
                require_id(!association || !ASR::is_a<Var_t>(*actual) ||
                        (!ASRUtils::is_allocatable(callee_param->m_type) &&
                         (!ASRUtils::is_pointer(callee_param->m_type) ||
                          callee_param->m_intent == intentType::In)),
                    "asr.verify.association.actual_attributes",
                    "A data association is neither an allocation slot nor a defining pointer slot");

                // Skip detailed checks for self argument (args[0] in method calls)
                if (i == 0 && is_method && !nopass) {
                    continue;
                }

                ASR::expr_t* passed_arg_expr = x.m_args[i].m_value;

                if (passed_arg_expr == nullptr) {
                    // A template is never compiled: the nested_vars pass
                    // gives the frame dummy to the internal procedures of
                    // a host, its instances, but not to its definition.
                    if (callee_param->m_presence != ASR::presenceType::Optional &&
                            !_inside_template) {
                        require(false, "Required argument " +
                                    std::string(callee_param->m_name) +
                                    " cannot be nullptr.");
                    }
                    continue;
                }

                ASR::ttype_t *actual_type =
                    typed_expr_type(passed_arg_expr);
                ASR::ttype_t *formal_type = inherited.empty() ? callee_param->m_type
                    : ASRUtils::substitute_type_parameters(*inherited_al,
                        callee_param->m_type, inherited);
                require_with_loc_id(!actual_type || !ASRUtils::is_trait_erased(actual_type) ||
                        ASRUtils::is_trait_erased(formal_type),
                    "asr.verify.trait_erased.boundary",
                    "An erased value can only be passed to an erased dummy",
                    passed_arg_expr->base.loc);
                if (actual_type && ASRUtils::is_trait_erased(formal_type)) {
                    require_with_loc_id(trait_erased_type_matches(*func, formal_type,
                            actual_type, x.m_args, x.n_args),
                        "asr.verify.trait_erased.argument",
                        "An erased argument must have the type its dictionary argument describes",
                        passed_arg_expr->base.loc);
                    continue;
                }
                if (actual_type && (ASR::is_a<TraitObjectType_t>(
                        *ASRUtils::extract_type(formal_type)) ||
                        ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(actual_type)))) {
                    bool slot = ASRUtils::is_trait_owner(formal_type);
                    bool pointer = ASRUtils::is_trait_pointer(formal_type);
                    bool pointer_actual = pointer &&
                        ((ASRUtils::is_trait_pointer(actual_type) &&
                          (ASR::is_a<Var_t>(*passed_arg_expr) ||
                           (callee_param->m_intent == intentType::In &&
                            (ASR::is_a<PointerNullConstant_t>(*passed_arg_expr) ||
                             ASR::is_a<TraitProject_t>(*passed_arg_expr))))) ||
                         (callee_param->m_intent == intentType::In &&
                          ASR::is_a<TraitObjectType_t>(*actual_type) &&
                          ASRUtils::is_valid_pointer_assignment_target(passed_arg_expr)));
                    require_with_loc_id(
                        ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(formal_type)) &&
                        ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(actual_type)) &&
                        (slot ? ASRUtils::is_trait_owner(actual_type) &&
                            (check_external ? ASRUtils::trait_owner_variable(passed_arg_expr) != nullptr
                                : ASR::is_a<Var_t>(*passed_arg_expr) ||
                                  ASR::is_a<StructInstanceMember_t>(*passed_arg_expr))
                            : pointer ? pointer_actual
                            : ASRUtils::is_trait_array_owner(formal_type)
                                ? ASRUtils::is_trait_array_owner_designator(passed_arg_expr)
                            : ASRUtils::is_trait_array(formal_type)
                                ? ASRUtils::is_trait_array(ASRUtils::type_get_past_allocatable(
                                        actual_type)) &&
                                    (ASR::is_a<TraitPack_t>(*ASRUtils::get_past_array_physical_cast(
                                        passed_arg_expr)) ||
                                     ASR::is_a<Var_t>(*ASRUtils::get_past_array_physical_cast(
                                        passed_arg_expr)) ||
                                     ASR::is_a<ArraySection_t>(*ASRUtils::get_past_array_physical_cast(
                                        passed_arg_expr)) ||
                                     ASRUtils::is_trait_array_owning_designator(
                                        ASRUtils::get_past_array_physical_cast(passed_arg_expr)))
                            : ASR::is_a<TraitObjectType_t>(*actual_type)) &&
                        ASRUtils::check_equal_type(formal_type, actual_type,
                            func->m_args[i], passed_arg_expr),
                        "asr.verify.trait_owner.argument",
                        "Trait arguments require the same declared contract and explicit slot or borrow association",
                        passed_arg_expr->base.loc);
                    if (slot) {
                        verify_trait_owner(passed_arg_expr, passed_arg_expr->base.loc,
                            callee_param->m_intent != intentType::In);
                    }
                    if (pointer && callee_param->m_intent != intentType::In) {
                        verify_trait_pointer(passed_arg_expr, passed_arg_expr->base.loc, true);
                    }
                    // A defining borrowed view designates its actual's
                    // payload and never borrows a value.
                    require_with_loc_id(!check_external || slot || pointer ||
                            callee_param->m_intent != intentType::InOut ||
                            ASRUtils::association_is_definable(
                                ASRUtils::get_past_array_physical_cast(passed_arg_expr)),
                        "asr.verify.trait_view.definable_actual",
                        "An intent(inout) borrowed trait view requires a definable payload",
                        passed_arg_expr->base.loc);
                }
                // Derived type arguments are skipped for the same reason
                // as in the signature check above, and this also covers a
                // polymorphic argument passed as a pointer or allocatable,
                // whose type only looks like a plain struct once those
                // wrappers are stripped.
                bool struct_argument = is_struct_like_type(actual_type)
                    || is_struct_like_type(formal_type);
                bool procedure_argument = is_procedure_type(actual_type)
                    || is_procedure_type(formal_type);
                // A generic restriction keeps the function form of its
                // interfaces (subroutine_from_function), while an actual
                // function is lowered to a subroutine; a call of it in a
                // generic body is never code-generated.
                ASR::symbol_t *callee_symbol = ASRUtils::symbol_get_past_external(x.m_name);
                ASR::FunctionType_t *actual_procedure = as_procedure_type(actual_type);
                ASR::FunctionType_t *formal_procedure = as_procedure_type(formal_type);
                bool lowered = callee_symbol && ASR::is_a<ASR::Function_t>(*callee_symbol) &&
                    ASRUtils::get_FunctionType(
                        ASR::down_cast<ASR::Function_t>(callee_symbol))->m_is_restriction &&
                    actual_procedure && formal_procedure &&
                    !actual_procedure->m_return_var_type && formal_procedure->m_return_var_type;
                if (procedure_argument && !lowered) {
                    verify_procedure_interface(
                        actual_type, formal_type,
                        "Procedure argument '" +
                        std::string(callee_param->m_name) + "'",
                        passed_arg_expr->base.loc);
                }
                // A type-bound call is checked like any other: only its
                // passed-object dummy argument is special, and the loop has
                // already skipped that one.
                if (actual_type && !diagnostics.has_error() &&
                        !ASRUtils::is_intrinsic_symbol(x.m_name) &&
                        !struct_argument &&
                        !procedure_argument) {
                    // These three describe how the implementation receives
                    // its arguments. With --implicit-interface the frontend
                    // infers an interface from one call site rather than
                    // reading a declared one, and ASR cannot yet tell the two
                    // apart, so they are only applied where the procedure
                    // itself is in hand.
                    bool callee_is_defined =
                        ASRUtils::get_FunctionType(func)->m_deftype ==
                            ASR::deftypeType::Implementation;
                    // check_equal_type strips Allocatable and Pointer.
                    // An allocatable or pointer dummy requires an actual
                    // of the same wrapper; the other direction is valid
                    // Fortran (an allocatable actual may be passed to a
                    // nonallocatable dummy). A scalar actual for an array
                    // dummy (or the converse) is invalid, except for
                    // assumed-rank and elemental. Sequence association can
                    // pass a 2-D actual to a 1-D dummy, so ranks of two
                    // arrays need not match.
                    if (callee_is_defined &&
                            ASRUtils::is_allocatable(formal_type)) {
                        require_with_loc_id(
                            ASRUtils::is_allocatable(actual_type) ||
                                ASRUtils::is_existential_string_array_element(passed_arg_expr),
                            "asr.verify.call.actual_allocatable_matches_formal",
                            "Actual argument type " +
                                ASRUtils::get_type_code(actual_type) +
                                " is not allocatable, but the dummy is " +
                                ASRUtils::get_type_code(formal_type),
                            passed_arg_expr->base.loc);
                    }
                    // A pointer dummy takes a pointer actual, except when it
                    // is INTENT(IN): that one may also take any valid target
                    // for it, and becomes associated with the actual.
                    if (callee_is_defined &&
                            ASRUtils::is_pointer(formal_type) &&
                            callee_param->m_intent != ASR::intentType::In) {
                        require_with_loc_id(
                            ASRUtils::is_pointer(actual_type),
                            "asr.verify.call.actual_pointer_matches_formal",
                            "Actual argument type " +
                                ASRUtils::get_type_code(actual_type) +
                                " is not a pointer, but the dummy is " +
                                ASRUtils::get_type_code(formal_type),
                            passed_arg_expr->base.loc);
                    }
                    bool formal_assumed_rank = ASRUtils::is_array(formal_type)
                        && ASRUtils::extract_physical_type(formal_type)
                            == ASR::array_physical_typeType::AssumedRankArray;
                    bool elemental = ASRUtils::get_FunctionType(func)
                        ->m_elemental;
                    if (callee_is_defined && !formal_assumed_rank &&
                            !elemental) {
                        bool actual_is_array =
                            ASRUtils::is_array(actual_type);
                        bool formal_is_array =
                            ASRUtils::is_array(formal_type);
                        // Sequence association: an explicit-shape or
                        // assumed-size dummy may be given an array element,
                        // which is a scalar, and then covers the actual's
                        // array from that element on. No other dummy may:
                        // an assumed-shape one takes its extents from the
                        // actual, and an allocatable or pointer one carries
                        // the actual's own storage.
                        bool formal_takes_element = false;
                        if (formal_is_array && !actual_is_array &&
                                !ASRUtils::is_allocatable(formal_type) &&
                                !ASRUtils::is_pointer(formal_type)) {
                            ASR::Array_t *formal_array =
                                ASR::down_cast<ASR::Array_t>(formal_type);
                            // Assumed size: the last extent is the caller's.
                            formal_takes_element =
                                formal_array->m_physical_type ==
                                    ASR::array_physical_typeType::PointerArray ||
                                formal_array->m_physical_type ==
                                    ASR::array_physical_typeType::UnboundedPointerArray;
                            for (size_t d = 0; d < formal_array->n_dims; d++) {
                                // Explicit shape: the dummy states its own.
                                if (formal_array->m_dims[d].m_length
                                        != nullptr) {
                                    formal_takes_element = true;
                                    break;
                                }
                            }
                        }
                        require_with_loc_id(
                            actual_is_array == formal_is_array ||
                                formal_takes_element,
                            "asr.verify.call.actual_rank_matches_formal",
                            "Actual argument type " +
                                ASRUtils::get_type_code(actual_type) +
                                " does not match formal argument rank of "
                                "type " +
                                ASRUtils::get_type_code(formal_type),
                            passed_arg_expr->base.loc);
                    }
                    require_with_loc_id(
                        ASRUtils::check_equal_type(
                            actual_type, formal_type,
                            type_context(passed_arg_expr),
                            type_context(func->m_args[i])),
                        "asr.verify.call.actual_type_matches_formal",
                        "Actual argument type " +
                            ASRUtils::get_type_code(actual_type) +
                            " does not match formal argument type " +
                            ASRUtils::get_type_code(formal_type),
                        passed_arg_expr->base.loc);
                }

                if (check_external &&
                    !ASR::is_a<ASR::FunctionType_t>(*callee_param->m_type) &&
                    (callee_param->m_intent == ASR::intentType::Out ||
                     callee_param->m_intent == ASR::intentType::InOut)) {
                    require_with_loc(ASRUtils::is_modifiable_actual_argument_expr(passed_arg_expr),
                        "Non-variable expression in variable definition context "
                        "(actual argument to INTENT = OUT/INOUT)",
                        passed_arg_expr->base.loc);

                    ASR::expr_t *defined_arg = ASRUtils::get_past_physical_casts(
                        ASRUtils::get_past_buffer_cast(passed_arg_expr));
                    if (defined_arg && ASR::is_a<ASR::TraitRecover_t>(*defined_arg)) {
                        defined_arg = ASR::down_cast<ASR::TraitRecover_t>(defined_arg)->m_value;
                    }
                    // An adapter defines the payload of a defining view only.
                    if (defined_arg && ASR::is_a<ASR::TraitReceiver_t>(*defined_arg)) {
                        defined_arg = ASR::down_cast<ASR::TraitReceiver_t>(defined_arg)->m_view;
                    }
                    if (defined_arg && ASR::is_a<ASR::Var_t>(*defined_arg)) {
                        ASR::symbol_t* passed_sym = ASR::down_cast<ASR::Var_t>(defined_arg)->m_v;
                        if (ASR::is_a<ASR::Variable_t>(*passed_sym)) {
                            ASR::Variable_t* passed_var = ASR::down_cast<ASR::Variable_t>(passed_sym);
                            require_with_loc(
                                !ASRUtils::is_intent_in_passed_to_modifying_dummy(
                                    passed_var, callee_param),
                                "Argument `" + std::string(passed_var->m_name) +
                                "` with intent(in) passed to a dummy argument with modifying intent",
                                passed_arg_expr->base.loc
                            );
                        }
                    }
                }
            }

            for (size_t i = x.n_args; i < func->n_args; i++) {
                require(ASR::is_a<ASR::Var_t>(*func->m_args[i]),
                    "Function argument must be a Var.");
                ASR::symbol_t* arg_sym = ASR::down_cast<ASR::Var_t>(func->m_args[i])->m_v;
                if (ASR::is_a<ASR::Variable_t>(*arg_sym)) {
                    ASR::Variable_t* callee_param = ASR::down_cast<ASR::Variable_t>(arg_sym);
                    // A template is never compiled: the nested_vars pass
                    // gives the frame dummy to the internal procedures of
                    // a host, its instances, but not to its definition.
                    if (callee_param->m_presence != ASR::presenceType::Optional &&
                            !_inside_template) {
                        require(false, "Required argument " +
                                    std::string(callee_param->m_name) +
                                    " cannot be nullptr.");
                    }
                }
            }
        }

        bool _inside_call_copy = _inside_call;
        _inside_call = true;
        for (size_t i=0; i<x.n_args; i++) {
            if( x.m_args[i].m_value ) {
                const ASR::asr_t* prev_bc_expr = _buffer_cast_expr;
                const ASR::Variable_t* prev_bc_dummy = _buffer_cast_dummy;
                ASR::expr_t* prev_bc_formal_expr = _buffer_cast_formal_expr;
                _buffer_cast_expr = nullptr;
                _buffer_cast_dummy = nullptr;
                _buffer_cast_formal_expr = nullptr;
                if (func && i < func->n_args && ASR::is_a<ASR::Var_t>(*func->m_args[i])) {
                    ASR::symbol_t* arg_sym = ASR::down_cast<ASR::Var_t>(func->m_args[i])->m_v;
                    if (ASR::is_a<ASR::Variable_t>(*arg_sym)) {
                        _buffer_cast_expr = &x.m_args[i].m_value->base;
                        _buffer_cast_dummy = ASR::down_cast<ASR::Variable_t>(arg_sym);
                        _buffer_cast_formal_expr = func->m_args[i];
                    }
                }
                visit_expr(*(x.m_args[i].m_value));
                _buffer_cast_expr = prev_bc_expr;
                _buffer_cast_dummy = prev_bc_dummy;
                _buffer_cast_formal_expr = prev_bc_formal_expr;
            }
        }
        _inside_call = _inside_call_copy;
    }

    void visit_BufferCast(const ASR::BufferCast_t& x) {
        require(x.m_arg != nullptr, "BufferCast arg cannot be nullptr");
        require(x.m_type != nullptr, "BufferCast type cannot be nullptr");
        require(x.m_value == nullptr, "BufferCast value must be nullptr");
        require(_inside_call, "BufferCast may only appear as a call argument");
        require(!ASR::is_a<ASR::BufferCast_t>(*x.m_arg),
            "BufferCast cannot wrap another BufferCast");
        require(!ASRUtils::is_allocatable(x.m_type) && !ASRUtils::is_pointer(x.m_type),
            "BufferCast target type cannot be allocatable or pointer");
        struct HasFunctionParamInType : public BaseWalkVisitor<HasFunctionParamInType> {
            bool found = false;
            void visit_FunctionParam(const ASR::FunctionParam_t&) { found = true; }
        };
        HasFunctionParamInType fp_checker;
        fp_checker.visit_ttype(*x.m_type);
        require(!fp_checker.found,
            "BufferCast target type must not contain unresolved FunctionParam");
        if (check_external) {
            require(&x.base.base == _buffer_cast_expr &&
                    _buffer_cast_dummy != nullptr &&
                    _buffer_cast_dummy->m_ignore_tkr != nullptr,
                "BufferCast may only appear as a direct top-level call argument for an ignore_tkr dummy");
            const ASR::ignore_tkr_t& tkr = *_buffer_cast_dummy->m_ignore_tkr;
            require(tkr.m_type || tkr.m_kind || tkr.m_rank,
                "BufferCast requires ignore_tkr type, kind, or rank relaxation on dummy");
            ASR::ttype_t* arg_full_type = ASRUtils::expr_type(x.m_arg);
            require(ASRUtils::check_ignore_tkr_type_match(
                    arg_full_type, x.m_type, tkr,
                    type_context(x.m_arg), type_context(_buffer_cast_formal_expr)),
                "BufferCast argument type is incompatible with formal type under ignore_tkr");
            ASR::ttype_t* arg_t = ASRUtils::type_get_past_allocatable_pointer(arg_full_type);
            bool formal_is_desc = ASRUtils::is_descriptor_dummy_for_ignore_tkr(_buffer_cast_dummy);
            if (formal_is_desc) {
                if (ASRUtils::is_array(arg_t)) {
                    ASR::array_physical_typeType pt = ASR::down_cast<ASR::Array_t>(arg_t)->m_physical_type;
                    require(pt == ASR::DescriptorArray || pt == ASR::AssumedRankArray,
                        "BufferCast array argument for descriptor dummy must be a descriptor array");
                    if (!tkr.m_rank && !ASRUtils::is_assumed_rank_array(x.m_type)) {
                        require(ASRUtils::extract_n_dims_from_ttype(arg_t) ==
                                ASRUtils::extract_n_dims_from_ttype(x.m_type),
                            "BufferCast descriptor argument rank must match formal rank when rank is not ignored");
                    }
                } else {
                    require(ASRUtils::is_assumed_rank_array(x.m_type),
                        "BufferCast scalar argument cannot target a non-assumed-rank descriptor dummy");
                    if (ASRUtils::is_character(*arg_t)) {
                        require(ASRUtils::get_string_type(arg_t)->m_physical_type == ASR::DescriptorString,
                            "BufferCast scalar character argument for descriptor dummy must be DescriptorString");
                    }
                }
            } else {
                if (ASRUtils::is_array(arg_t)) {
                    ASR::array_physical_typeType pt = ASR::down_cast<ASR::Array_t>(arg_t)->m_physical_type;
                    require(pt != ASR::DescriptorArray && pt != ASR::FixedSizeArray &&
                            pt != ASR::AssumedRankArray && pt != ASR::SIMDArray,
                        "BufferCast array argument for non-descriptor dummy must be physically normalized");
                }
                if (!ASRUtils::is_array(arg_t) && ASRUtils::is_character(*arg_t)) {
                    require(ASRUtils::get_string_type(arg_t)->m_physical_type != ASR::DescriptorString,
                        "BufferCast scalar character argument must be physically normalized to CChar");
                }
            }
        }
        const ASR::asr_t* prev_bc_expr = _buffer_cast_expr;
        const ASR::Variable_t* prev_bc_dummy = _buffer_cast_dummy;
        ASR::expr_t* prev_bc_formal_expr = _buffer_cast_formal_expr;
        _buffer_cast_expr = nullptr;
        _buffer_cast_dummy = nullptr;
        _buffer_cast_formal_expr = nullptr;
        BaseWalkVisitor<VerifyVisitor>::visit_BufferCast(x);
        _buffer_cast_expr = prev_bc_expr;
        _buffer_cast_dummy = prev_bc_dummy;
        _buffer_cast_formal_expr = prev_bc_formal_expr;
    }

    void visit_BitCast(const ASR::BitCast_t& x) {
        BaseWalkVisitor<VerifyVisitor>::visit_BitCast(x);
        require(!ASR::is_a<ASR::Pointer_t>(*x.m_type) &&
                !ASR::is_a<ASR::Allocatable_t>(*x.m_type),
            "BitCast result type must not be Pointer or Allocatable");
    }

    void visit_ArrayPhysicalCast(const ASR::ArrayPhysicalCast_t& x) {
        BaseWalkVisitor<VerifyVisitor>::visit_ArrayPhysicalCast(x);
        if( x.m_old != ASR::array_physical_typeType::DescriptorArray ) {
            require(x.m_new != x.m_old, "ArrayPhysicalCast is redundant, "
                "the old physical type and new physical type must be different.");
        }
        if(check_external){
            // Corner case, the rank(0) view of an assumed-rank array. Inside
            // a `rank (n)` block of `select rank`, uses of the selector are
            // wrapped in a cast with old = AssumedRankArray and new =
            // DescriptorArray, whose type is a rank n array. For `rank (0)`
            // the selector is a scalar, so the type is the scalar element
            // type, while new stays DescriptorArray: the scalar is read
            // through the data pointer of the assumed-rank descriptor. A
            // scalar has no physical type, so instead of comparing new with
            // the type, new is required to be DescriptorArray in this case.
            // It is recognized by old = AssumedRankArray and a type that is
            // not an array (`ASRUtils::is_array`).
            bool is_rank0_scalar = (x.m_old == ASR::array_physical_typeType::AssumedRankArray
                                    && !ASRUtils::is_array(x.m_type));
            if (is_rank0_scalar) {
                require(x.m_new == ASR::array_physical_typeType::DescriptorArray,
                    "the rank(0) cast of an assumed-rank array must have "
                    "DescriptorArray as its new physical type");
            } else {
                require(x.m_new == ASRUtils::extract_physical_type(x.m_type),
                    "Destination physical type conflicts with the physical type of target");
            }
            require(x.m_old == ASRUtils::extract_physical_type(ASRUtils::expr_type(x.m_arg)),
                "Old physical type conflicts with the physical type of argument " + std::to_string(x.m_old)
                + " " + std::to_string(ASRUtils::extract_physical_type(ASRUtils::expr_type(x.m_arg))));
            bool _inside_array_physical_cast_type_copy = _inside_array_physical_cast_type;
            _inside_array_physical_cast_type = true;
            bool _processing_assumed_rank_array_copy = _processing_assumed_rank_array;
            bool _processing_unbounded_pointer_array_copy = _processing_unbounded_pointer_array;
            if (x.m_old == ASR::array_physical_typeType::AssumedRankArray) {
                _processing_assumed_rank_array = true;
            }
            if (x.m_old == ASR::array_physical_typeType::UnboundedPointerArray ||
                    x.m_new == ASR::array_physical_typeType::UnboundedPointerArray) {
                // An UnboundedPointerArray has no extent, so neither does a
                // cast from or to one (as from the PointerArray of an
                // assumed-size dummy of a bind(c) procedure)
                _processing_unbounded_pointer_array = true;
            }
            visit_ttype(*x.m_type);
            _processing_assumed_rank_array = _processing_assumed_rank_array_copy;
            _processing_unbounded_pointer_array = _processing_unbounded_pointer_array_copy;
            _inside_array_physical_cast_type = _inside_array_physical_cast_type_copy;
        }
    }

    // A launch and the kernel it launches are made together, and the passes
    // between the two rewrite both: what one of them does to a kernel dummy
    // it has to do to the argument the launch passes in that position. The
    // launch is laid out argument by argument against the kernel's own
    // dummies, so the two lists have to stay the same length, and each dummy
    // has to be a variable to read that layout from.
    void verify_gpu_kernel_launch_signature(const GpuKernelLaunch_t &x,
            const ASR::Function_t &kernel) {
        std::string kernel_name(kernel.m_name);
        require_id(x.n_args == kernel.n_args,
            "asr.verify.gpu_kernel_launch.argument_count",
            "GpuKernelLaunch passes " + std::to_string(x.n_args) +
                " arguments to kernel '" + kernel_name + "', which declares " +
                std::to_string(kernel.n_args));
        for (size_t i = 0; i < x.n_args; i++) {
            std::string at = "GpuKernelLaunch argument " +
                std::to_string(i + 1) + " of '" + kernel_name + "'";
            require_id(x.m_args[i].m_value != nullptr,
                "asr.verify.gpu_kernel_launch.argument_present",
                at + " is absent; a kernel launch has no optional argument");
            ASR::symbol_t *dummy = nullptr;
            if (ASR::is_a<ASR::Var_t>(*kernel.m_args[i])) {
                dummy = ASRUtils::symbol_get_past_external(
                    ASR::down_cast<ASR::Var_t>(kernel.m_args[i])->m_v);
            }
            require_id(dummy && ASR::is_a<ASR::Variable_t>(*dummy),
                "asr.verify.gpu_kernel_launch.dummy_is_a_variable",
                "the kernel dummy for " + at + " is not a variable");
            verify_gpu_kernel_launch_argument(x, at, x.m_args[i].m_value,
                ASR::down_cast<ASR::Variable_t>(dummy));
        }
    }

    // The block of bytes the host hands over for an argument is the one the
    // device reads for the dummy in that position, so the two have to
    // describe the same value. Not the same type: a kernel dummy carries the
    // data and not the descriptor, so it drops the allocatable or pointer
    // wrapper the argument may have, and the passes between the launch and
    // its expansion give the two sides different array physical types and put
    // the kernel's own arrays in a device address space. What is left, and
    // what the layout is read from, is the element type, its kind and the
    // rank.
    void verify_gpu_kernel_launch_argument(const GpuKernelLaunch_t &x,
            const std::string &at, ASR::expr_t *arg,
            ASR::Variable_t *dummy) {
        ASR::ttype_t *arg_type = ASRUtils::expr_type(arg);
        ASR::ttype_t *arg_element = ASRUtils::extract_type(arg_type);
        ASR::ttype_t *dummy_element = ASRUtils::extract_type(dummy->m_type);
        std::string mismatch = at + " is " +
            ASRUtils::type_to_str_fortran_symbol(arg_element,
                ASR::is_a<ASR::StructType_t>(*arg_element)
                    ? ASRUtils::get_struct_sym_from_struct_expr(arg)
                    : nullptr, true) +
            ", but the dummy '" + std::string(dummy->m_name) +
            "' the device reads it as is " +
            ASRUtils::type_to_str_fortran_symbol(dummy_element,
                dummy->m_type_declaration, true);
        require_id(arg_element->type == dummy_element->type,
            "asr.verify.gpu_kernel_launch.argument_element_type", mismatch);
        require_id(ASRUtils::extract_kind_from_ttype_t(arg_element) ==
                ASRUtils::extract_kind_from_ttype_t(dummy_element),
            "asr.verify.gpu_kernel_launch.argument_element_kind", mismatch);
        require_id(ASRUtils::extract_n_dims_from_ttype(arg_type) ==
                ASRUtils::extract_n_dims_from_ttype(dummy->m_type),
            "asr.verify.gpu_kernel_launch.argument_rank",
            at + " has rank " +
                std::to_string(ASRUtils::extract_n_dims_from_ttype(arg_type)) +
                ", but the dummy '" + std::string(dummy->m_name) +
                "' the device reads it as has rank " +
                std::to_string(ASRUtils::extract_n_dims_from_ttype(
                    dummy->m_type)));
        require_id(ASRUtils::is_class_type(arg_element) ==
                ASRUtils::is_class_type(dummy_element),
            "asr.verify.gpu_kernel_launch.argument_polymorphism", mismatch);
        if (ASRUtils::is_class_type(arg_element)) {
            verify_gpu_kernel_launch_class_argument(x, at, arg, arg_type);
        }
    }

    // A polymorphic argument is represented by a class container -- a type
    // descriptor beside a pointer to the data -- while the kernel is
    // generated against the declared type, so the launch hands the kernel a
    // copy of the declared type's own components rather than the container
    // itself. A container the launch cannot make that copy of would be
    // uploaded as it stands and read as the declared type, which is the
    // descriptor read as data: an unlimited polymorphic argument has no
    // declared type to copy, an array of a polymorphic type has one container
    // per element, and a declared type the launch cannot look up has no
    // components to copy. `gpu_offload` keeps such a loop on the host rather
    // than launching it, and that is what is required here.
    void verify_gpu_kernel_launch_class_argument(const GpuKernelLaunch_t &x,
            const std::string &at, ASR::expr_t *arg, ASR::ttype_t *arg_type) {
        require_id(!ASRUtils::is_unlimited_polymorphic_type(arg_type),
            "asr.verify.gpu_kernel_launch.unlimited_polymorphic_argument",
            at + " is unlimited polymorphic, which has no declared type for "
                "the device to read it as");
        require_id(!ASRUtils::is_array(arg_type),
            "asr.verify.gpu_kernel_launch.polymorphic_array_argument",
            at + " is an array of a polymorphic type, which the device would "
                "read as an array of class containers");
        ASR::symbol_t *struct_sym = ASRUtils::symbol_get_past_external(
            ASRUtils::get_struct_sym_from_struct_expr(arg));
        require_id(struct_sym && ASR::is_a<ASR::Struct_t>(*struct_sym),
            "asr.verify.gpu_kernel_launch.polymorphic_declared_type",
            at + " is polymorphic and its declared type is not known, so the "
                "device has no layout to read it as");
    }

    void verify_gpu_kernel_layout(const Function_t &x) {
        const Function_t &kernel = x;
        require_id(ASRUtils::is_device_kernel(&kernel.base),
            "asr.verify.gpu_layout.kernel",
            "only a kernel may own a GPU launch layout");
        const auto &layout = *kernel.m_gpu;
        std::set<ASR::symbol_t*> device_functions;
        for (size_t i = 0; i < layout.n_device_functions; i++) {
            ASR::symbol_t *procedure = layout.m_device_functions[i];
            require_id(procedure && ASR::is_a<ASR::Function_t>(*procedure) &&
                    ASRUtils::runs_on_device(
                        *ASR::down_cast<ASR::Function_t>(procedure)) &&
                    device_functions.insert(procedure).second,
                "asr.verify.gpu_layout.device_function",
                "the GPU call graph must contain distinct device procedures");
            const auto *function = ASR::down_cast<ASR::Function_t>(procedure);
            for (auto *callee : ASRUtils::get_called_functions(function->m_body,
                    function->n_body, true)) {
                require_id(device_functions.count(&callee->base) != 0,
                    "asr.verify.gpu_layout.device_call_order",
                    "GPU callees must precede their callers in the device call graph");
            }
        }
        for (auto *callee : ASRUtils::get_called_functions(kernel.m_body,
                kernel.n_body, true)) {
            require_id(device_functions.count(&callee->base) != 0,
                "asr.verify.gpu_layout.device_call",
                "every kernel callee must belong to the verified device call graph");
        }
        require_id(layout.m_source_argument_count >= 0 &&
                (size_t)layout.m_source_argument_count <= kernel.n_args,
            "asr.verify.gpu_layout.source_arguments",
            "GPU layout has an invalid source argument count");
        std::set<ASR::symbol_t*> bound;
        size_t offset_count = 0;
        auto verify_argument = [&](const gpu_kernel_argument_t &arg,
                bool buffer) {
            require_id(arg.m_argument_index >= 0 &&
                    (size_t)arg.m_argument_index < kernel.n_args,
                "asr.verify.gpu_layout.argument_index",
                "GPU layout argument index is outside the kernel signature");
            require_id(ASR::is_a<ASR::Var_t>(
                    *kernel.m_args[arg.m_argument_index]) &&
                    ASR::down_cast<ASR::Var_t>(
                        kernel.m_args[arg.m_argument_index])->m_v ==
                        arg.m_variable,
                "asr.verify.gpu_layout.argument_identity",
                "GPU layout must refer to the kernel dummy in its argument slot");
            require_id(arg.m_type != nullptr,
                "asr.verify.gpu_layout.argument_type",
                "GPU layout argument must have an explicit element type");
            if (arg.m_kind == gpu_argument_kindType::GpuPackedOffset) {
                require_id(!buffer && layout.m_packed &&
                        arg.m_dimension >= 0 &&
                        (size_t)arg.m_dimension < layout.n_buffers,
                    "asr.verify.gpu_layout.packed_offset",
                    "GPU packed offset must identify a buffer in a packed layout");
                offset_count++;
            } else if (arg.m_kind == gpu_argument_kindType::GpuArrayExtent) {
                require_id(!buffer && arg.m_dimension >= 0 &&
                        arg.m_dimension < ASRUtils::extract_n_dims_from_ttype(
                            ASRUtils::symbol_type(arg.m_variable)),
                    "asr.verify.gpu_layout.array_dimension",
                    "GPU array extent must identify a dimension of its argument");
            } else if (!arg.m_member) {
                require_id(buffer
                        ? (arg.m_kind == gpu_argument_kindType::GpuArray ||
                           arg.m_kind == gpu_argument_kindType::GpuStruct ||
                           arg.m_kind == gpu_argument_kindType::GpuClass)
                        : arg.m_kind == gpu_argument_kindType::GpuScalar,
                    "asr.verify.gpu_layout.argument_role",
                    "a primary GPU binding must have an array, struct, class or scalar role");
                require_id(bound.insert(arg.m_variable).second,
                    "asr.verify.gpu_layout.duplicate_argument",
                    "a GPU argument may have only one primary binding");
                bool array = ASRUtils::is_array(
                    ASRUtils::symbol_type(arg.m_variable));
                bool structure = ASR::is_a<ASR::StructType_t>(
                    *ASRUtils::extract_type(ASRUtils::symbol_type(arg.m_variable)));
                require_id(buffer == (array || structure),
                    "asr.verify.gpu_layout.argument_storage",
                    "GPU arrays and derived types must have buffer bindings");
                if (buffer) {
                    bool polymorphic = ASRUtils::is_class_type(
                        ASRUtils::extract_type(ASRUtils::symbol_type(arg.m_variable)));
                    require_id(array
                            ? arg.m_kind == gpu_argument_kindType::GpuArray
                            : arg.m_kind == (polymorphic
                                ? gpu_argument_kindType::GpuClass
                                : gpu_argument_kindType::GpuStruct),
                        "asr.verify.gpu_layout.buffer_role",
                        "a GPU buffer role must match its declared argument representation");
                }
            } else {
                require_id(buffer && ASR::is_a<ASR::Variable_t>(*arg.m_member) &&
                        (arg.m_kind == gpu_argument_kindType::GpuMemberData ||
                         arg.m_kind == gpu_argument_kindType::GpuMemberOffsets ||
                         arg.m_kind == gpu_argument_kindType::GpuMemberSizes),
                    "asr.verify.gpu_layout.member_binding",
                    "a GPU component buffer must have a component and a buffer role");
                auto *variable = ASR::down_cast<ASR::Variable_t>(arg.m_variable);
                ASR::symbol_t *declaration = ASRUtils::symbol_get_past_external(
                    variable->m_type_declaration);
                require_id(ASRUtils::is_array(variable->m_type) && declaration &&
                        ASR::is_a<ASR::Struct_t>(*declaration),
                    "asr.verify.gpu_layout.member_owner",
                    "a GPU component buffer must belong to a declared derived-type array");
                bool found = false;
                for (auto &member : ASRUtils::collect_allocatable_array_members(
                        ASR::down_cast<ASR::Struct_t>(declaration))) {
                    found |= &member.second->base == arg.m_member;
                }
                require_id(found, "asr.verify.gpu_layout.member_identity",
                    "a GPU component binding must refer to a member of its argument's type");
            }
        };
        for (size_t i = 0; i < layout.n_buffers; i++) {
            verify_argument(layout.m_buffers[i], true);
        }
        for (size_t i = 0; i < layout.n_scalars; i++) {
            verify_argument(layout.m_scalars[i], false);
        }
        require_id(bound.size() == kernel.n_args,
            "asr.verify.gpu_layout.complete_arguments",
            "every kernel dummy must have a GPU layout binding");
        require_id(offset_count == (layout.m_packed ? layout.n_buffers : 0),
            "asr.verify.gpu_layout.complete_offsets",
            "a packed GPU layout must have one offset per buffer");

        struct ExtentVariables : ASR::BaseWalkVisitor<ExtentVariables> {
            std::set<ASR::symbol_t*> variables;
            std::vector<std::string> calls;
            bool host_evaluable = true;
            void visit_expr(const ASR::expr_t &expression) {
                switch (expression.type) {
                    case ASR::exprType::IntegerConstant:
                    case ASR::exprType::LogicalConstant:
                    case ASR::exprType::Var:
                    case ASR::exprType::IntegerBinOp:
                    case ASR::exprType::IntegerUnaryMinus:
                    case ASR::exprType::IntegerCompare:
                    case ASR::exprType::IfExp:
                    case ASR::exprType::Cast:
                    case ASR::exprType::ArraySize:
                    case ASR::exprType::ArrayBound:
                    case ASR::exprType::ArrayItem:
                    case ASR::exprType::ArrayPhysicalCast:
                    case ASR::exprType::StructInstanceMember:
                    // An extent that changes from thread to thread is
                    // written over the thread index; the host evaluates it
                    // for every thread of the launch.
                    case ASR::exprType::GpuThreadIndex:
                    case ASR::exprType::GpuBlockIndex:
                    case ASR::exprType::GpuBlockSize:
                        ASR::BaseWalkVisitor<ExtentVariables>::visit_expr(expression);
                        break;
                    // max(0, n), the extent of an explicit-shape array.
                    case ASR::exprType::IntrinsicElementalFunction:
                        if (ASRUtils::is_intrinsic_max(
                                (const ASR::IntrinsicElementalFunction_t &)
                                    expression)) {
                            ASR::BaseWalkVisitor<ExtentVariables>::visit_expr(
                                expression);
                        } else {
                            host_evaluable = false;
                        }
                        break;
                    // A function without side effects, which the host
                    // calls before the launch.
                    case ASR::exprType::FunctionCall: {
                        const ASR::FunctionCall_t &call =
                            (const ASR::FunctionCall_t &)expression;
                        ASR::symbol_t *callee =
                            ASRUtils::symbol_get_past_external(call.m_name);
                        if (callee == nullptr ||
                                !ASR::is_a<ASR::Function_t>(*callee)) {
                            host_evaluable = false;
                            break;
                        }
                        if (!ASRUtils::is_side_effect_free_function(
                                *ASR::down_cast<ASR::Function_t>(callee))) {
                            host_evaluable = false;
                            break;
                        }
                        calls.push_back(ASRUtils::symbol_name(call.m_name));
                        ASR::BaseWalkVisitor<ExtentVariables>::visit_expr(expression);
                        break;
                    }
                    default: host_evaluable = false;
                }
            }
            void visit_Var(const ASR::Var_t &x) {
                variables.insert(ASRUtils::symbol_get_past_external(x.m_v));
            }
            void visit_ttype(const ASR::ttype_t &) {}
        };
        std::set<ASR::symbol_t*> source_arguments;
        for (int64_t i = 0; i < layout.m_source_argument_count; i++) {
            source_arguments.insert(
                ASR::down_cast<ASR::Var_t>(kernel.m_args[i])->m_v);
        }
        std::set<ASR::symbol_t*> workspaces, extent_parameters;
        std::map<ASR::symbol_t*, ASR::expr_t*> allocation_parameters;
        std::set<ASR::symbol_t*> address_taken;
        bool guarded_workspace = false;
        for (size_t i = 0; i < layout.n_workspaces; i++) {
            guarded_workspace |= layout.m_workspaces[i].m_allocation_if != nullptr;
        }
        if (guarded_workspace) {
            SymbolTable *root = kernel.m_symtab;
            while (root->parent) root = root->parent;
            require_id(ASRUtils::is_tu_scope(root),
                "asr.verify.gpu_layout.allocation_scope",
                "a guarded GPU workspace must have its complete program context");
            gpu_collect_address_taken(
                *ASR::down_cast2<ASR::TranslationUnit_t>(root->asr_owner),
                address_taken);
        }
        int64_t slot = (layout.m_packed ? 1 : layout.n_buffers) +
            (layout.n_scalars > 0);
        for (size_t i = 0; i < layout.n_workspaces; i++) {
            const auto &workspace = layout.m_workspaces[i];
            require_id(workspace.m_variable &&
                    ASR::is_a<ASR::Variable_t>(*workspace.m_variable) &&
                    workspaces.insert(workspace.m_variable).second,
                "asr.verify.gpu_layout.workspace_identity",
                "a GPU workspace must identify a distinct local variable");
            require_id(workspace.n_dims == (size_t)
                    ASRUtils::extract_n_dims_from_ttype(
                        ASRUtils::symbol_type(workspace.m_variable)),
                "asr.verify.gpu_layout.workspace_rank",
                "GPU workspace dimensions must match the local array rank");
            require_id(workspace.m_buffer_index == slot++,
                "asr.verify.gpu_layout.workspace_slot",
                "GPU workspace slots must follow the argument buffers");
            require_id(workspace.m_element_size ==
                    ASRUtils::extract_kind_from_ttype_t(ASRUtils::extract_type(
                        ASRUtils::symbol_type(workspace.m_variable))),
                "asr.verify.gpu_layout.workspace_element_size",
                "GPU workspace element size must match its array element kind");
            require_id((workspace.m_allocation_if != nullptr) ==
                    (workspace.m_allocation_parameter != nullptr),
                "asr.verify.gpu_layout.allocation_pair",
                "a GPU workspace allocation condition must have a captured parameter");
            if (workspace.m_allocation_if) {
                auto *condition = workspace.m_allocation_if;
                auto *parameter = workspace.m_allocation_parameter;
                require_id(ASRUtils::is_logical(*ASRUtils::expr_type(condition)) &&
                        gpu_uniform_workspace_condition(condition,
                            source_arguments, kernel.m_symtab, address_taken),
                    "asr.verify.gpu_layout.allocation_uniform",
                    "a GPU workspace allocation condition must be a stable uniform logical");
                require_id(bound.count(parameter) && !source_arguments.count(parameter) &&
                        !extent_parameters.count(parameter) &&
                        ASRUtils::check_equal_type(ASRUtils::symbol_type(parameter),
                            ASRUtils::expr_type(condition), nullptr, nullptr),
                    "asr.verify.gpu_layout.allocation_parameter",
                    "a GPU allocation condition must have a generated logical parameter");
                auto inserted = allocation_parameters.emplace(parameter, condition);
                require_id(inserted.second || gpu_same_workspace_condition(
                        inserted.first->second, condition),
                    "asr.verify.gpu_layout.allocation_capture",
                    "a shared GPU allocation parameter must capture the same condition");
                auto changed = gpu_symbols_changed_in(kernel.m_body, kernel.n_body);
                std::set<ASR::symbol_t*> refs;
                gpu_collect_value_symbols(condition, refs);
                refs.insert(parameter);
                for (auto *symbol : refs) {
                    require_id(!gpu_writes_symbol(*changed, symbol),
                        "asr.verify.gpu_layout.allocation_stable",
                        "a GPU allocation condition must not change in the kernel");
                }
                auto guards = gpu_workspace_data_guards(kernel, workspace.m_variable);
                bool dominated = false;
                for (const auto &guard : guards) {
                    bool negated;
                    auto *test = gpu_workspace_condition(guard.branch->m_test, negated);
                    bool matches = guard.on_true == workspace.m_allocation_on_true &&
                        ASR::is_a<ASR::Var_t>(*test) &&
                        ASR::down_cast<ASR::Var_t>(test)->m_v == parameter;
                    if (!matches) continue;
                    dominated = true;
                    for (auto *scope : guard.use_scopes) {
                        require_id(gpu_uniform_workspace_condition(condition,
                                source_arguments, scope, address_taken),
                            "asr.verify.gpu_layout.allocation_uniform",
                            "GPU allocation condition reads must respect use-site attributes");
                    }
                    for (const auto &site : guard.sites) {
                        require_id(gpu_uniform_workspace_condition(condition,
                                source_arguments, site.scope, address_taken),
                            "asr.verify.gpu_layout.allocation_uniform",
                            "GPU allocation conditions must respect every branch scope");
                    }
                }
                require_id(dominated &&
                        !gpu_may_be_aliased(workspace.m_variable, address_taken),
                    "asr.verify.gpu_layout.allocation_dominance",
                    "every GPU workspace data use must be guarded by its captured condition");
            }
            for (size_t d = 0; d < workspace.n_dims; d++) {
                const auto &dim = workspace.m_dims[d];
                require_id(dim.m_extent && ASRUtils::is_integer(
                        *ASRUtils::expr_type(dim.m_extent)) &&
                        !ASRUtils::is_array(ASRUtils::expr_type(dim.m_extent)),
                    "asr.verify.gpu_layout.workspace_extent",
                    "a GPU workspace extent must be an integer scalar expression");
                ExtentVariables refs;
                refs.visit_expr(*dim.m_extent);
                // The kernel depends on what its layout calls.
                function_dependencies.insert(function_dependencies.end(),
                    refs.calls.begin(), refs.calls.end());
                require_id(refs.host_evaluable,
                    "asr.verify.gpu_layout.host_evaluable_expression",
                    "a GPU workspace extent must contain only host-evaluable operations");
                for (ASR::symbol_t *symbol : refs.variables) {
                    require_id(source_arguments.count(symbol) != 0,
                        "asr.verify.gpu_layout.host_evaluable_extent",
                        "a GPU workspace extent may reference only source kernel arguments");
                }
                if (dim.m_parameter) {
                    require_id(bound.count(dim.m_parameter) &&
                            !source_arguments.count(dim.m_parameter) &&
                            !allocation_parameters.count(dim.m_parameter) &&
                            extent_parameters.insert(dim.m_parameter).second,
                        "asr.verify.gpu_layout.extent_parameter",
                        "a runtime GPU extent must have a distinct generated kernel parameter");
                    require_id(ASRUtils::check_equal_type(
                            ASRUtils::symbol_type(dim.m_parameter),
                            ASRUtils::expr_type(dim.m_extent), nullptr, nullptr),
                        "asr.verify.gpu_layout.extent_parameter_type",
                        "a GPU extent parameter must preserve the extent expression type");
                } else {
                    require_id(ASRUtils::expr_value(dim.m_extent) != nullptr,
                        "asr.verify.gpu_layout.constant_extent",
                        "a GPU extent without a parameter must be constant");
                }
            }
        }
        // The parameter giving the lanes of an iteration, when there is
        // one, follows the extent parameters: it is the last one.
        if (layout.m_lanes) {
            require_id(kernel.n_args > 0 && ASR::is_a<ASR::Var_t>(
                    *kernel.m_args[kernel.n_args - 1]) &&
                    ASR::down_cast<ASR::Var_t>(kernel.m_args[kernel.n_args - 1])
                        ->m_v == layout.m_lanes &&
                    bound.count(layout.m_lanes) &&
                    ASRUtils::is_integer(*ASRUtils::symbol_type(
                        layout.m_lanes)),
                "asr.verify.gpu_layout.lanes",
                "the lanes of a GPU kernel must be its last parameter, an "
                "integer scalar");
        }
        require_id(extent_parameters.size() + layout.m_source_argument_count
                + allocation_parameters.size()
                + (layout.m_lanes ? 1 : 0) == kernel.n_args,
            "asr.verify.gpu_layout.complete_extent_parameters",
            "every generated GPU parameter must belong to a workspace dimension or condition");
    }

    void visit_GpuKernelLaunch(const GpuKernelLaunch_t &x) {
        require_id(ASRUtils::is_device_kernel(x.m_kernel),
            "asr.verify.gpu_kernel_launch.kernel_runs_on_device",
            "GpuKernelLaunch::m_kernel '" +
                std::string(ASRUtils::symbol_name(x.m_kernel)) +
                "' must be a function that runs on the device");
        verify_gpu_kernel_launch_signature(x,
            *ASR::down_cast<ASR::Function_t>(x.m_kernel));
        const auto &kernel = *ASR::down_cast<ASR::Function_t>(x.m_kernel);
        if (kernel.m_gpu) {
            std::set<ASR::symbol_t*> actual_arguments, address_taken;
            for (int64_t i = 0; i < kernel.m_gpu->m_source_argument_count; i++) {
                gpu_collect_value_symbols(x.m_args[i].m_value, actual_arguments);
            }
            bool guarded = false;
            for (size_t w = 0; w < kernel.m_gpu->n_workspaces; w++) {
                guarded |= kernel.m_gpu->m_workspaces[w].m_allocation_if != nullptr;
            }
            if (guarded) {
                SymbolTable *root = current_symtab;
                while (root->parent) root = root->parent;
                gpu_collect_address_taken(
                    *ASR::down_cast2<ASR::TranslationUnit_t>(root->asr_owner),
                    address_taken);
                Allocator allocator(1024 * 1024);
                for (size_t w = 0; w < kernel.m_gpu->n_workspaces; w++) {
                    auto *condition = kernel.m_gpu->m_workspaces[w].m_allocation_if;
                    if (!condition) continue;
                    auto *bound = gpu_bind_kernel_expression(allocator, kernel,
                        x.m_args, kernel.m_gpu->m_source_argument_count, condition);
                    require_id(bound && gpu_uniform_workspace_condition(bound,
                            actual_arguments, current_symtab, address_taken),
                        "asr.verify.gpu_kernel_launch.allocation_binding",
                        "every GPU launch must bind a safe uniform allocation condition");
                }
            }
        }
        require_id(x.m_component_fit == nullptr ||
                ASR::is_a<ASR::Block_t>(*x.m_component_fit),
            "asr.verify.gpu_kernel_launch.component_fit_is_block",
            "GpuKernelLaunch::m_component_fit must be a Block");
        for (size_t i = 0; i < x.n_scratch; i++) {
            const ASR::gpu_scratch_buffer_t &scratch = x.m_scratch[i];
            bool in_range = scratch.m_argument_index >= 0 &&
                (size_t)scratch.m_argument_index < x.n_args;
            require_id(in_range,
                "asr.verify.gpu_kernel_launch.scratch_argument",
                "a GpuKernelLaunch scratch buffer must name an argument of "
                "the launch");
            if (!in_range) continue;
            ASR::expr_t *actual =
                x.m_args[scratch.m_argument_index].m_value;
            require_id(actual != nullptr &&
                    ASR::is_a<ASR::Var_t>(*actual) &&
                    ASRUtils::is_allocatable(ASRUtils::expr_type(actual)) &&
                    ASRUtils::is_array(ASRUtils::expr_type(actual)),
                "asr.verify.gpu_kernel_launch.scratch_actual",
                "the actual argument of a GpuKernelLaunch scratch buffer "
                "must be an allocatable array variable");
            require_id(ASRUtils::is_integer(*ASRUtils::expr_type(
                    scratch.m_size)) && (scratch.m_read_back == nullptr ||
                    ASRUtils::is_integer(*ASRUtils::expr_type(
                        scratch.m_read_back))),
                "asr.verify.gpu_kernel_launch.scratch_size",
                "the size and read-back count of a GpuKernelLaunch scratch "
                "buffer must be integers");
        }
        require_id(x.n_overwritten == x.n_overwritten_if,
            "asr.verify.gpu_kernel_launch.overwritten_count",
            "a GpuKernelLaunch must give one condition per overwritten array");
        for (size_t i = 0; i < x.n_overwritten && i < x.n_overwritten_if;
                i++) {
            require_id(ASRUtils::is_array(ASRUtils::expr_type(
                    x.m_overwritten[i])),
                "asr.verify.gpu_kernel_launch.overwritten_array",
                "an overwritten buffer of a GpuKernelLaunch must be an "
                "array");
            ASR::ttype_t *condition = ASRUtils::expr_type(
                x.m_overwritten_if[i]);
            require_id(ASRUtils::is_logical(*condition) &&
                    !ASRUtils::is_array(condition),
                "asr.verify.gpu_kernel_launch.overwritten_condition",
                "the condition of an overwritten buffer of a GpuKernelLaunch "
                "must be a scalar logical");
        }
        verify_gpu_kernel_launch_chunks(x,
            *ASR::down_cast<ASR::Function_t>(x.m_kernel));
        BaseWalkVisitor<VerifyVisitor>::visit_GpuKernelLaunch(x);
    }

    // The dimensions a launch may split into chunks (gpu_launch_dimension):
    // the bound parameters of each are scalar integer parameters of the
    // kernel, and the product of the constant extents of the dimensions a
    // chunk covers whole is positive exactly when there are dimensions to
    // split. The chunks of a launch count its iterations; one whose kernel
    // runs several threads per iteration (lanes) starts that many threads
    // per iteration of each chunk. The flag that tells the kernel whether
    // it runs the first chunk is a scalar integer parameter too, distinct
    // from the bound parameters, and only a launch that may run in chunks
    // has one.
    void verify_gpu_kernel_launch_chunks(const GpuKernelLaunch_t &x,
            const ASR::Function_t &kernel) {
        auto is_integer_parameter = [&](ASR::symbol_t *parameter) {
            for (size_t i = 0; i < kernel.n_args; i++) {
                if (!ASR::is_a<ASR::Var_t>(*kernel.m_args[i])
                        || ASR::down_cast<ASR::Var_t>(
                            kernel.m_args[i])->m_v != parameter) {
                    continue;
                }
                ASR::ttype_t *type = ASRUtils::symbol_type(parameter);
                return ASRUtils::is_integer(*type)
                    && !ASRUtils::is_array(type);
            }
            return false;
        };
        for (size_t i = 0; i < x.n_chunk_dimensions; i++) {
            const ASR::gpu_launch_dimension_t &dim = x.m_chunk_dimensions[i];
            require_id(is_integer_parameter(dim.m_start_parameter)
                    && is_integer_parameter(dim.m_end_parameter),
                "asr.verify.gpu_kernel_launch.chunk_parameter_kind",
                "the bound parameters of a GpuKernelLaunch chunk dimension "
                "must be scalar integer parameters of its kernel");
        }
        require_id(x.n_chunk_dimensions == 0
                ? x.m_chunk_fixed_iterations == 0
                : x.m_chunk_fixed_iterations > 0,
            "asr.verify.gpu_kernel_launch.chunk_fixed_iterations",
            "a GpuKernelLaunch with chunk dimensions must have positive "
            "chunk_fixed_iterations, and one without must have 0");
        if (x.m_first_chunk_parameter != nullptr) {
            require_id(x.n_chunk_dimensions > 0,
                "asr.verify.gpu_kernel_launch.first_chunk_without_chunks",
                "only a GpuKernelLaunch with chunk dimensions can have a "
                "first chunk parameter");
            require_id(is_integer_parameter(x.m_first_chunk_parameter),
                "asr.verify.gpu_kernel_launch.first_chunk_parameter_kind",
                "the first chunk parameter of a GpuKernelLaunch must be a "
                "scalar integer parameter of its kernel");
            bool is_bound = false;
            for (size_t i = 0; i < x.n_chunk_dimensions; i++) {
                const ASR::gpu_launch_dimension_t &dim =
                    x.m_chunk_dimensions[i];
                is_bound = is_bound
                    || x.m_first_chunk_parameter == dim.m_start_parameter
                    || x.m_first_chunk_parameter == dim.m_end_parameter;
            }
            require_id(!is_bound,
                "asr.verify.gpu_kernel_launch.first_chunk_bound_parameter",
                "the first chunk parameter of a GpuKernelLaunch cannot be a "
                "bound parameter of one of its chunk dimensions");
        }
    }

    // The procedure whose code `scope` belongs to, past the BLOCK and
    // ASSOCIATE constructs in it, or nullptr.
    static const ASR::Function_t* enclosing_function(SymbolTable *scope) {
        while (scope != nullptr && scope->asr_owner != nullptr &&
                scope->asr_owner->type == ASR::asrType::symbol) {
            ASR::symbol_t *owner = ASR::down_cast<ASR::symbol_t>(
                scope->asr_owner);
            if (ASR::is_a<ASR::Function_t>(*owner)) {
                return ASR::down_cast<ASR::Function_t>(owner);
            }
            if (!ASR::is_a<ASR::Block_t>(*owner) &&
                    !ASR::is_a<ASR::AssociateBlock_t>(*owner)) {
                return nullptr;
            }
            scope = scope->parent;
        }
        return nullptr;
    }

    // A device heap allocation takes its elements with an atomic add to
    // the next free element of an arena, an element of the integer(4)
    // heap state, and gets the old value back. Only device code has one.
    void visit_GpuAtomicFetchAdd(const GpuAtomicFetchAdd_t &x) {
        const ASR::Function_t *fn = enclosing_function(current_symtab);
        require_id(fn != nullptr && ASRUtils::is_device_only_function(*fn),
            "asr.verify.gpu_atomic_fetch_add.device_code",
            "GpuAtomicFetchAdd is only allowed in device code");
        ASR::expr_t *target = ASRUtils::get_past_array_physical_cast(
            x.m_target);
        require_id(ASR::is_a<ASR::ArrayItem_t>(*target),
            "asr.verify.gpu_atomic_fetch_add.target_array_element",
            "GpuAtomicFetchAdd::m_target must be an element of an array");
        auto is_int4 = [](ASR::ttype_t *t) {
            return t != nullptr && ASR::is_a<ASR::Integer_t>(*t) &&
                ASR::down_cast<ASR::Integer_t>(t)->m_kind == 4;
        };
        require_id(is_int4(ASRUtils::expr_type(x.m_target)),
            "asr.verify.gpu_atomic_fetch_add.target_type",
            "GpuAtomicFetchAdd::m_target must be an integer(4) scalar");
        require_id(is_int4(ASRUtils::expr_type(x.m_increment)),
            "asr.verify.gpu_atomic_fetch_add.increment_type",
            "GpuAtomicFetchAdd::m_increment must be an integer(4) scalar");
        require_id(is_int4(x.m_type),
            "asr.verify.gpu_atomic_fetch_add.result_type",
            "GpuAtomicFetchAdd::m_type must be integer(4), the type of "
            "its target");
        require_id(x.m_value == nullptr,
            "asr.verify.gpu_atomic_fetch_add.value",
            "GpuAtomicFetchAdd has no compile-time value");
        BaseWalkVisitor<VerifyVisitor>::visit_GpuAtomicFetchAdd(x);
    }

    // The combination of a reduction of elements of arrays on the device
    // (gpu_offload_array_reduction.h): only device code has one, every item
    // combines a contribution into an element of its type, an integer or a
    // real of kind 4 or 8, with an operation the device combines, and the
    // scratch buffer is an integer(8) array.
    void visit_GpuReduceCombine(const GpuReduceCombine_t &x) {
        const ASR::Function_t *fn = enclosing_function(current_symtab);
        require_id(fn != nullptr && ASRUtils::is_device_only_function(*fn),
            "asr.verify.gpu_reduce_combine.device_code",
            "GpuReduceCombine is only allowed in device code");
        for (size_t i = 0; i < x.n_items; i++) {
            const ASR::gpu_reduce_item_t &item = x.m_items[i];
            require_id(ASR::is_a<ASR::ArrayItem_t>(
                    *ASRUtils::get_past_array_physical_cast(item.m_target)),
                "asr.verify.gpu_reduce_combine.target",
                "GpuReduceCombine item target must be an element of an "
                "array");
            ASR::ttype_t *t = ASRUtils::expr_type(item.m_target);
            int kind = ASRUtils::extract_kind_from_ttype_t(t);
            require_id((ASRUtils::is_integer(*t) || ASRUtils::is_real(*t))
                    && (kind == 4 || kind == 8)
                    && ASRUtils::check_equal_type(t,
                        ASRUtils::expr_type(item.m_value), item.m_target,
                        item.m_value),
                "asr.verify.gpu_reduce_combine.type",
                "GpuReduceCombine item must be an integer or a real of kind "
                "4 or 8, and its value of the same type");
            require_id(item.m_initial == nullptr
                    || (ASRUtils::expr_value(item.m_initial) != nullptr
                        && ASRUtils::check_equal_type(t,
                            ASRUtils::expr_type(item.m_initial),
                            item.m_target, item.m_initial)),
                "asr.verify.gpu_reduce_combine.initial",
                "GpuReduceCombine item initial value must be a constant of "
                "the type of its target");
            require_id(item.m_op == ASR::reduction_opType::ReduceAdd
                    || item.m_op == ASR::reduction_opType::ReduceMul
                    || item.m_op == ASR::reduction_opType::ReduceMIN
                    || item.m_op == ASR::reduction_opType::ReduceMAX,
                "asr.verify.gpu_reduce_combine.op",
                "GpuReduceCombine item must add, multiply, or take the "
                "minimum or the maximum");
        }
        require_id(x.m_first == nullptr
                || ASRUtils::is_integer(*ASRUtils::expr_type(x.m_first)),
            "asr.verify.gpu_reduce_combine.first",
            "GpuReduceCombine::m_first must be an integer");
        require_id(ASRUtils::is_integer(*ASRUtils::expr_type(x.m_threads)),
            "asr.verify.gpu_reduce_combine.threads",
            "GpuReduceCombine::m_threads must be an integer");
        // The items not combined with atomic updates go through the scratch
        // buffer.
        bool needs_scratch = false;
        for (size_t i = 0; i < x.n_items; i++) {
            needs_scratch = needs_scratch
                || !gpu_reduce_item_atomic(x.m_items[i]);
        }
        require_id(needs_scratch == (x.m_scratch != nullptr),
            "asr.verify.gpu_reduce_combine.scratch",
            "GpuReduceCombine::m_scratch is present exactly when an item is "
            "not combined with atomic updates");
        if (x.m_scratch != nullptr) {
            ASR::ttype_t *scratch = ASRUtils::expr_type(x.m_scratch);
            require_id(ASR::is_a<ASR::Var_t>(*x.m_scratch)
                    && ASRUtils::is_array(scratch)
                    && ASRUtils::extract_n_dims_from_ttype(scratch) == 1
                    && ASRUtils::is_integer(*ASRUtils::extract_type(scratch))
                    && ASRUtils::extract_kind_from_ttype_t(scratch) == 8,
                "asr.verify.gpu_reduce_combine.scratch",
                "GpuReduceCombine::m_scratch must be an integer(8) array");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_GpuReduceCombine(x);
    }

    // The lanes of an iteration exist only in a kernel laid out to run
    // each iteration on several of them (gpu_vector_lanes.cpp).
    bool in_kernel_with_lanes() {
        const ASR::Function_t *fn = enclosing_function(current_symtab);
        return fn != nullptr && fn->m_gpu != nullptr
            && fn->m_gpu->m_lanes != nullptr;
    }
    void visit_GpuLaneBarrier(const GpuLaneBarrier_t &x) {
        require_id(in_kernel_with_lanes(), "asr.verify.gpu_lanes.kernel",
            "GpuLaneBarrier is only allowed in a GPU kernel with lanes");
        BaseWalkVisitor<VerifyVisitor>::visit_GpuLaneBarrier(x);
    }
    void visit_GpuLaneIndex(const GpuLaneIndex_t &x) {
        require_id(in_kernel_with_lanes(), "asr.verify.gpu_lanes.kernel",
            "GpuLaneIndex is only allowed in a GPU kernel with lanes");
        require_id(ASRUtils::is_integer(*x.m_type) && x.m_value == nullptr,
            "asr.verify.gpu_lanes.index",
            "GpuLaneIndex must be an integer without a compile-time value");
        BaseWalkVisitor<VerifyVisitor>::visit_GpuLaneIndex(x);
    }
    void visit_GpuLaneBroadcast(const GpuLaneBroadcast_t &x) {
        require_id(in_kernel_with_lanes(), "asr.verify.gpu_lanes.kernel",
            "GpuLaneBroadcast is only allowed in a GPU kernel with lanes");
        ASR::ttype_t *t = ASRUtils::expr_type(x.m_arg);
        require_id(!ASRUtils::is_array(t) && (ASRUtils::is_integer(*t)
                || ASRUtils::is_real(*t) || ASRUtils::is_logical(*t))
                && ASRUtils::check_equal_type(t, x.m_type, nullptr, nullptr)
                && x.m_value == nullptr,
            "asr.verify.gpu_lanes.broadcast",
            "GpuLaneBroadcast must broadcast an integer, real or logical "
            "scalar of its own type");
        BaseWalkVisitor<VerifyVisitor>::visit_GpuLaneBroadcast(x);
    }

    // In a kernel with lanes, the lanes of an iteration combine what they
    // hold; in a kernel without, the 32 threads of a warp do (the threads
    // of a reduction share a slot per warp, gpu_offload.cpp).
    void visit_GpuLaneReduce(const GpuLaneReduce_t &x) {
        const ASR::Function_t *fn = enclosing_function(current_symtab);
        require_id(fn != nullptr && ASRUtils::get_exec_space(*fn)
                == ASR::exec_spaceType::Kernel,
            "asr.verify.gpu_lanes.kernel",
            "GpuLaneReduce is only allowed in a GPU kernel");
        ASR::ttype_t *t = ASRUtils::expr_type(x.m_arg);
        require_id(!ASRUtils::is_array(t) && (ASRUtils::is_integer(*t)
                || ASRUtils::is_real(*t))
                && ASRUtils::check_equal_type(t, x.m_type, nullptr, nullptr)
                && (x.m_op == ASR::reduction_opType::ReduceAdd
                    || x.m_op == ASR::reduction_opType::ReduceMul
                    || x.m_op == ASR::reduction_opType::ReduceMIN
                    || x.m_op == ASR::reduction_opType::ReduceMAX)
                && x.m_value == nullptr && x.m_width >= 0 && x.m_width <= 32
                && (x.m_width & (x.m_width - 1)) == 0,
            "asr.verify.gpu_lanes.reduce",
            "GpuLaneReduce must combine an integer or real scalar of its own "
            "type with +, *, min or max, over the lanes of the iteration or "
            "groups of a power of two of them up to 32");
        BaseWalkVisitor<VerifyVisitor>::visit_GpuLaneReduce(x);
    }
    // Records the function and module dependencies that a call to
    // `name` as a subroutine introduces in the current scope.
    void record_subroutine_call_dependencies(ASR::symbol_t *name) {
        ASR::symbol_t* asr_owner_sym = nullptr;
        if(current_symtab->asr_owner &&  ASR::is_a<ASR::symbol_t>(*current_symtab->asr_owner) ) {
            asr_owner_sym = ASR::down_cast<ASR::symbol_t>(current_symtab->asr_owner);
        }

        SymbolTable* temp_scope = current_symtab;

        if (asr_owner_sym &&
            !ASR::is_a<ASR::ExternalSymbol_t>(*name) &&
            !ASR::is_a<ASR::Variable_t>(*name)) {
            while (temp_scope->parent && temp_scope->asr_owner &&
                   ASR::is_a<ASR::symbol_t>(*temp_scope->asr_owner)) {
                ASR::symbol_t* temp_owner_sym =
                    ASR::down_cast<ASR::symbol_t>(temp_scope->asr_owner);
                if (!ASR::is_a<ASR::AssociateBlock_t>(*temp_owner_sym) &&
                    !ASR::is_a<ASR::Block_t>(*temp_owner_sym)) {
                    break;
                }
                temp_scope = temp_scope->parent;
            }
            if (!ASRUtils::is_scope_between(ASRUtils::symbol_parent_symtab(name),
                    current_symtab, temp_scope)) {
                function_dependencies.push_back(std::string(ASRUtils::symbol_name(name)));
            }
        }

        if( ASR::is_a<ASR::ExternalSymbol_t>(*name) ) {
            ASR::ExternalSymbol_t* ext_name = ASR::down_cast<ASR::ExternalSymbol_t>(name);
            if( ext_name->m_external && ASR::is_a<ASR::Module_t>(*ASRUtils::get_asr_owner(ext_name->m_external)) ) {
                module_dependencies.push_back(std::string(ext_name->m_module_name));
            }
        }
    }

    void visit_SubroutineCall(const SubroutineCall_t &x) {
        if (check_external) {
            auto *owner = ASRUtils::get_asr_owner(
                ASRUtils::symbol_get_past_external(x.m_name));
            require_id(!owner || !ASR::is_a<TraitRuntimeContract_t>(*owner)
                    || _inside_trait_subroutine,
                "asr.verify.trait_call.dynamic_required",
                "A runtime contract interface must be invoked through its witness slot");
        }
        require(symtab_in_scope(current_symtab, x.m_name),
            "SubroutineCall::m_name '" + std::string(symbol_name(x.m_name)) + "' cannot point outside of its symbol table");
        if (check_external) {
            ASR::symbol_t *s = ASRUtils::symbol_get_past_external(x.m_name);
            if (ASR::is_a<ASR::Variable_t>(*s)) {
                ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(s);
                require(v->m_type_declaration && ASR::is_a<ASR::Function_t>(*ASRUtils::symbol_get_past_external(v->m_type_declaration)),
                    "SubroutineCall::m_name '" + std::string(symbol_name(x.m_name)) + "' is a Variable, but does not point to Function");
                require(ASR::is_a<ASR::FunctionType_t>(*ASRUtils::type_get_past_pointer(v->m_type)),
                    "SubroutineCall::m_name '" + std::string(symbol_name(x.m_name)) + "' is a Variable, but the type is not FunctionType");
            } else {
                require(ASR::is_a<ASR::Function_t>(*s) ||
                        ASR::is_a<ASR::StructMethodDeclaration_t>(*s),
                    "SubroutineCall::m_name '" + std::string(symbol_name(x.m_name)) + "' must be a Function or StructMethodDeclaration.");
                require(!ASR::is_a<ASR::Function_t>(*s) ||
                        !ASRUtils::is_bare_implicit_interface(*ASR::down_cast<ASR::Function_t>(s)),
                    "SubroutineCall::m_name '" + std::string(symbol_name(x.m_name)) + "' was declared external with no interface; the call must reference the signature inferred at this call site.");
            }
            // A CALL statement discards no result, because a procedure
            // invoked by one has none to discard.
            ASR::symbol_t *called = s;
            if (ASR::is_a<ASR::StructMethodDeclaration_t>(*called)) {
                called = ASRUtils::symbol_get_past_external(
                    ASR::down_cast<ASR::StructMethodDeclaration_t>(
                        called)->m_proc);
            }
            if (called != nullptr && ASR::is_a<ASR::Function_t>(*called)) {
                require_id(ASR::down_cast<ASR::Function_t>(
                        called)->m_return_var == nullptr,
                    "asr.verify.call.subroutine_returns_nothing",
                    "SubroutineCall::m_name '" +
                    std::string(symbol_name(x.m_name)) +
                    "' returns a value, so it cannot be called as a "
                    "subroutine");
            }
        }

        record_subroutine_call_dependencies(x.m_name);

        verify_args(x);
        verify_frame_actuals(x);
        if (check_string_length_arguments) verify_hidden_string_length_actuals(x);
    }

    void visit_AssociateBlockCall(const AssociateBlockCall_t &x) {
        require(symtab_in_scope(current_symtab, x.m_m),
            "AssociateBlockCall::m_name '" + std::string(symbol_name(x.m_m)) +
                "' cannot point outside of its symbol table");
        require_id(ASR::is_a<ASR::AssociateBlock_t>(*x.m_m),
            "asr.verify.associate_block_call.target_is_associate_block",
            "AssociateBlockCall::m_m '" + std::string(symbol_name(x.m_m)) +
            "' must be an associate block");
    }

    ASR::symbol_t *get_parent_type_dt(ASR::symbol_t *dt) {
        ASR::symbol_t *parent = nullptr;
        switch (dt->type) {
            case (ASR::symbolType::Struct): {
                dt = ASRUtils::symbol_get_past_external(dt);
                ASR::Struct_t* der_type = ASR::down_cast<ASR::Struct_t>(dt);
                parent = der_type->m_parent;
                break;
            }
            default :
                require_with_loc(false,
                    "m_dt::m_v::m_type must point to a StructType type",
                    dt->base.loc);
        }
        return parent;
    }

    void visit_PointerNullConstant(const PointerNullConstant_t& x) {
        require(x.m_type != nullptr, "null() must have a type");
        if (check_external && ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(x.m_type))) {
            visit_ttype(*x.m_type);
            require_id(ASRUtils::is_trait_pointer(x.m_type),
                "asr.verify.trait_pointer.null_type",
                "A runtime trait null value must have pointer type");
            if (x.m_var_expr) {
                auto *mold_type = typed_expr_type(x.m_var_expr);
                bool owner_variable = ASRUtils::is_trait_owner(mold_type) &&
                    ASRUtils::trait_owner_variable(x.m_var_expr);
                require_id(mold_type &&
                        (ASRUtils::is_trait_pointer(mold_type) || owner_variable),
                    "asr.verify.trait_pointer.null_mold",
                    "A runtime trait null mold must be a pointer or allocatable variable");
                visit_ttype(*mold_type);
                require_id(ASRUtils::trait_contracts_equal(x.m_type, mold_type),
                    "asr.verify.trait_pointer.null_mold",
                    "A runtime trait null value must retain its mold's declared contract");
            }
        } else if (!ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(x.m_type))) {
            visit_ttype(*x.m_type);
        }
        if ( x.m_var_expr != nullptr ) {
            visit_expr(*x.m_var_expr);
        }
    }

    void visit_IntegerConstant(const IntegerConstant_t& x) {
        if (x.m_type != nullptr && ASRUtils::is_integer(*x.m_type) &&
                ASRUtils::extract_kind_from_ttype_t(x.m_type) == 16) {
            require(ASRUtils::int128_constant_unpack(x.m_n) != nullptr,
                "an integer(16) IntegerConstant must point to a 128-bit payload");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_IntegerConstant(x);
    }

    void visit_ComplexConstant(const ComplexConstant_t& x) {
        require(ASRUtils::is_complex(*x.m_type),
            "ComplexConstant::m_type must be a complex type");
        require(!ASRUtils::is_array(x.m_type),
            "ComplexConstant::m_type must not be an array");
        if (ASRUtils::complex_constant_is_r16(&x)) {
            require(ASRUtils::real_constant_unpack_r16(x.m_re) != nullptr &&
                    ASRUtils::real_constant_unpack_r16(x.m_im) != nullptr,
                "the parts of a complex(16) ComplexConstant must point to "
                "binary128 values");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_ComplexConstant(x);
    }

    void visit_ComplexConstructor(const ComplexConstructor_t& x) {
        if (x.m_value != nullptr) {
            // A complex(10) constant is a ComplexConstructor from two
            // real(10) constants, as a ComplexConstant holds no x87 parts.
            require(ASR::is_a<ASR::ComplexConstant_t>(*x.m_value) ||
                    (ASRUtils::extract_kind_from_ttype_t(x.m_type) == 10 &&
                     ASR::is_a<ASR::ComplexConstructor_t>(*x.m_value)),
                "ComplexConstructor::m_value must be a ComplexConstant");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_ComplexConstructor(x);
    }

    void visit_FunctionType(const FunctionType_t& x) {

        #define verify_nonscoped_ttype(ttype) non_global_symbol_visited = false; \
            visit_ttype(*ttype); \
            require(non_global_symbol_visited == false, \
                    "ASR::ttype_t in ASR::FunctionType" \
                    " cannot be tied to a scope."); \

        _is_return_type_string = false;
        if (x.m_return_var_type) {
            _is_return_type_string = ASRUtils::is_character(*x.m_return_var_type);
        }

        for( size_t i = 0; i < x.n_arg_types; i++ ) {
            verify_nonscoped_ttype(x.m_arg_types[i]);
        }
        if( x.m_return_var_type ) {
            verify_nonscoped_ttype(x.m_return_var_type);
        }
        require_id(x.m_deftype != ASR::deftypeType::ImplicitInterface ||
                x.n_arg_types == 0,
            "asr.verify.function_type.implicit_interface_has_no_arg_types",
            "a procedure type with an implicit interface must not list "
            "argument types");
    }

    // A FunctionPointerCast views a procedure through another procedure type:
    // either an interface symbol `to` whose signature is the cast's type, or,
    // without `to`, the opaque procedure type.
    void visit_FunctionPointerCast(const FunctionPointerCast_t &x) {
        BaseWalkVisitor<VerifyVisitor>::visit_FunctionPointerCast(x);
        require_id(ASR::is_a<ASR::FunctionType_t>(*x.m_type),
            "asr.verify.function_pointer_cast.type_is_procedure",
            "FunctionPointerCast type must be a procedure type");
        // The argument's type can only be taken once ExternalSymbols are
        // resolved: while a modfile is loaded the argument can be a
        // use-associated procedure of a module that is not loaded yet.
        if (check_external) {
            require_id(as_procedure_type(ASRUtils::expr_type(x.m_arg)) != nullptr,
                "asr.verify.function_pointer_cast.arg_is_procedure",
                "FunctionPointerCast argument must be a procedure");
        }
        if (x.m_to == nullptr) {
            require_id(ASRUtils::is_opaque_procedure_type(x.m_type),
                "asr.verify.function_pointer_cast.no_interface_is_opaque",
                "FunctionPointerCast without an interface must cast to the "
                "opaque procedure type");
            return;
        }
        require(symtab_in_scope(current_symtab, x.m_to),
            "FunctionPointerCast::m_to '" + std::string(symbol_name(x.m_to)) +
            "' cannot point outside of its symbol table");
        if (!check_external) return;
        ASR::symbol_t *to = ASRUtils::symbol_get_past_external(x.m_to);
        require_id(ASR::is_a<ASR::Function_t>(*to),
            "asr.verify.function_pointer_cast.interface_is_function",
            "FunctionPointerCast interface must be a procedure");
        if (!ASR::is_a<ASR::Function_t>(*to) ||
                !ASR::is_a<ASR::FunctionType_t>(*x.m_type)) {
            return;
        }
        ASR::Function_t *to_fn = ASR::down_cast<ASR::Function_t>(to);
        require_id(!ASRUtils::is_bare_implicit_interface(*to_fn),
            "asr.verify.function_pointer_cast.interface_is_explicit",
            "FunctionPointerCast interface '" + std::string(to_fn->m_name) +
            "' must be explicit");
        require_id(ASR::down_cast<ASR::FunctionType_t>(x.m_type)->n_arg_types
                == to_fn->n_args,
            "asr.verify.function_pointer_cast.type_matches_interface",
            "FunctionPointerCast type must have the arguments of interface '" +
            std::string(to_fn->m_name) + "'");
    }

    // A `storage_size` with a compile-time value is a TypeInquiry. Only that
    // of a character whose length is not a compile-time constant stays an
    // IntrinsicElementalFunction, which the intrinsic_function pass lowers
    // to the length of the character in bits.
    void verify_storage_size(const ASR::IntrinsicElementalFunction_t& x) {
        require_id(x.n_args == 1,
            "asr.verify.storage_size.one_argument",
            "StorageSize must have exactly one argument");
        if (x.n_args != 1) return;
        ASR::ttype_t* arg_type = ASRUtils::extract_type(
            ASRUtils::expr_type(x.m_args[0]));
        require_id(ASR::is_a<ASR::String_t>(*arg_type),
            "asr.verify.storage_size.character_argument",
            "StorageSize without a compile-time value must have a character "
            "argument; any other storage_size is a TypeInquiry");
        require_id(ASR::is_a<ASR::Integer_t>(*x.m_type),
            "asr.verify.storage_size.scalar_integer_result",
            "StorageSize must have a scalar integer type");
        require_id(!check_intrinsic_function,
            "asr.verify.storage_size.lowered",
            "StorageSize must be lowered by the intrinsic_function pass");
    }

    static bool intrinsic_has_type_parameter(ASR::expr_t *const *args, size_t n_args,
            ASR::ttype_t *ret_type) {
        if (ret_type) {
            ASR::ttype_t *ret_elem = ASRUtils::extract_type(ret_type);
            if (ret_elem && ASR::is_a<ASR::TypeParameter_t>(*ret_elem)) {
                return true;
            }
        }
        for (size_t i = 0; i < n_args; i++) {
            if (args[i]) {
                ASR::ttype_t *arg_elem = ASRUtils::extract_type(ASRUtils::expr_type(args[i]));
                if (arg_elem && ASR::is_a<ASR::TypeParameter_t>(*arg_elem)) {
                    return true;
                }
            }
        }
        return false;
    }

    void visit_IntrinsicElementalFunction(const ASR::IntrinsicElementalFunction_t& x) {
        verify_trait_erased_operands(x.m_args, x.n_args, "an intrinsic procedure");
        if( !check_external ) {
            BaseWalkVisitor<VerifyVisitor>::visit_IntrinsicElementalFunction(x);
            return ;
        }
        bool has_type_param = intrinsic_has_type_parameter(x.m_args, x.n_args, x.m_type);
        if (check_external && !_inside_template) {
            require_id(!has_type_param,
                "asr.verify.intrinsic_elemental.type_parameter",
                "TypeParameter in IntrinsicElementalFunction is only allowed inside a template");
        }
        if (!(_inside_template && has_type_param)) {
            ASRUtils::verify_function verify_ = ASRUtils::IntrinsicElementalFunctionRegistry
                ::get_verify_function(x.m_intrinsic_id);
            LCOMPILERS_ASSERT(verify_ != nullptr);
            verify_(x, diagnostics);
            if (x.m_intrinsic_id == static_cast<int64_t>(
                    ASRUtils::IntrinsicElementalFunctions::StorageSize)) {
                verify_storage_size(x);
            }
        }
        bool _inside_call_copy = _inside_call;
        _inside_call = true;
        BaseWalkVisitor<VerifyVisitor>::visit_IntrinsicElementalFunction(x);
        _inside_call = _inside_call_copy;
    }

    void visit_IntrinsicImpureFunction(const ASR::IntrinsicImpureFunction_t& x) {
        if (x.m_impure_intrinsic_id ==
                    static_cast<int64_t>(ASRUtils::IntrinsicImpureFunctions::Allocated) &&
                x.n_args == 1 && x.m_args &&
                ASRUtils::is_trait_owner(typed_expr_type(x.m_args[0]))) {
            require_id(check_external ? ASRUtils::trait_owner_variable(x.m_args[0]) != nullptr
                    : ASR::is_a<Var_t>(*x.m_args[0]) || ASR::is_a<StructInstanceMember_t>(*x.m_args[0]),
                "asr.verify.trait_owner.inquiry_variable",
                "An allocated inquiry requires a variable, not a function result");
        }
        if (check_external) {
            ASRUtils::verify_impure_function verify_ = ASRUtils::IntrinsicImpureFunctionRegistry
                ::get_verify_function(x.m_impure_intrinsic_id);
            if (verify_) {
                verify_(x, diagnostics);
            }
        }
        BaseWalkVisitor<VerifyVisitor>::visit_IntrinsicImpureFunction(x);
    }

    void visit_IntrinsicArrayFunction(const ASR::IntrinsicArrayFunction_t& x) {
        // Only the shape of an erased array can be inquired.
        if (x.m_arr_intrinsic_id !=
                static_cast<int64_t>(ASRUtils::IntrinsicArrayFunctions::Shape)) {
            verify_trait_erased_operands(x.m_args, x.n_args, "an intrinsic procedure");
        }
        if( !check_external ) {
            BaseWalkVisitor<VerifyVisitor>::visit_IntrinsicArrayFunction(x);
            return ;
        }
        bool has_type_param = intrinsic_has_type_parameter(x.m_args, x.n_args, x.m_type);
        if (check_external && !_inside_template) {
            require_id(!has_type_param,
                "asr.verify.intrinsic_array.type_parameter",
                "TypeParameter in IntrinsicArrayFunction is only allowed inside a template");
        }
        if (!(_inside_template && has_type_param)) {
            ASRUtils::verify_array_function verify_ = ASRUtils::IntrinsicArrayFunctionRegistry
                ::get_verify_function(x.m_arr_intrinsic_id);
            LCOMPILERS_ASSERT(verify_ != nullptr);
            verify_(x, diagnostics);
        }
        bool _inside_call_copy = _inside_call;
        _inside_call = true;
        BaseWalkVisitor<VerifyVisitor>::visit_IntrinsicArrayFunction(x);
        _inside_call = _inside_call_copy;
    }

    void visit_FunctionCall(const FunctionCall_t &x) {
        require(x.m_name,
            "FunctionCall::m_name must be present");
        require_with_loc_id(!x.m_type || !ASRUtils::is_array(x.m_type) ||
                !ASRUtils::is_trait_erased(x.m_type),
            "asr.verify.trait_erased.temporary",
            "Erased values have no array temporaries", x.base.base.loc);
        if (check_external) {
            auto *owner = ASRUtils::get_asr_owner(
                ASRUtils::symbol_get_past_external(x.m_name));
            require_id(!owner || !ASR::is_a<TraitRuntimeContract_t>(*owner) ||
                    (current_expr && ASR::is_a<TraitFunctionCall_t>(*current_expr)),
                "asr.verify.trait_call.dynamic_required",
                "A runtime contract interface must be invoked through its witness slot");
        }
        if (check_external && !_inside_template) {
            auto *function = ASRUtils::symbol_get_past_external(x.m_name);
            if (function && ASR::is_a<ASR::Function_t>(*function)) {
                bool intrinsic_restriction = false;
                auto *scope = ASRUtils::symbol_parent_symtab(function);
                auto *owner = ASRUtils::get_asr_owner(function);
                if (owner && ASR::is_a<ASR::Template_t>(*owner)) {
                    for (const auto &entry : scope->get_scope()) {
                        if (!ASR::is_a<ASR::TraitConstraint_t>(*entry.second)) continue;
                        auto *constraint = ASR::down_cast<ASR::TraitConstraint_t>(entry.second);
                        for (size_t i = 0; i < constraint->n_intrinsic_requirements; i++) {
                            intrinsic_restriction |=
                                constraint->m_intrinsic_requirements[i].m_procedure == function;
                        }
                    }
                }
                require_id(!intrinsic_restriction,
                    "asr.verify.call.unbound_restriction",
                    "A concrete executable cannot call an unbound intrinsic restriction");
            }
        }
        variable_dependencies.push_back(std::string(ASRUtils::symbol_name(x.m_name)));
        if (x.m_dt) {
            visit_expr(*x.m_dt);
        }
        ASR::symbol_t* asr_owner_sym = nullptr;
        if(current_symtab->asr_owner &&  ASR::is_a<ASR::symbol_t>(*current_symtab->asr_owner) ) {
            asr_owner_sym = ASR::down_cast<ASR::symbol_t>(current_symtab->asr_owner);
        }

        SymbolTable* temp_scope = current_symtab;

        if (asr_owner_sym &&
            !ASR::is_a<ASR::ExternalSymbol_t>(*x.m_name) &&
            !ASR::is_a<ASR::Variable_t>(*x.m_name)) {
            while (temp_scope->parent && temp_scope->asr_owner &&
                   ASR::is_a<ASR::symbol_t>(*temp_scope->asr_owner)) {
                ASR::symbol_t* temp_owner_sym =
                    ASR::down_cast<ASR::symbol_t>(temp_scope->asr_owner);
                if (!ASR::is_a<ASR::AssociateBlock_t>(*temp_owner_sym) &&
                    !ASR::is_a<ASR::Block_t>(*temp_owner_sym)) {
                    break;
                }
                temp_scope = temp_scope->parent;
            }
            if (!ASRUtils::is_scope_between(ASRUtils::symbol_parent_symtab(x.m_name),
                    current_symtab, temp_scope)) {
                function_dependencies.push_back(std::string(ASRUtils::symbol_name(x.m_name)));
            }
        }
        if (_return_var_or_intent_out  && _processing_dims &&
            temp_scope->get_counter() != ASRUtils::symbol_parent_symtab(x.m_name)->get_counter() &&
            !ASR::is_a<ASR::ExternalSymbol_t>(*x.m_name)) {
            function_dependencies.push_back(std::string(ASRUtils::symbol_name(x.m_name)));
        }

        if( ASR::is_a<ASR::ExternalSymbol_t>(*x.m_name) ) {
            ASR::ExternalSymbol_t* x_m_name = ASR::down_cast<ASR::ExternalSymbol_t>(x.m_name);
            if( x_m_name->m_external && ASR::is_a<ASR::Module_t>(*ASRUtils::get_asr_owner(x_m_name->m_external)) ) {
                module_dependencies.push_back(std::string(x_m_name->m_module_name));
            }
        }

        require(symtab_in_scope(current_symtab, x.m_name),
            "FunctionCall::m_name `" + std::string(symbol_name(x.m_name)) +
            "` cannot point outside of its symbol table");
        // Check both `name` and `orig_name` that `orig_name` points
        // to GenericProcedure (if applicable), both external and non
        // external
        const ASR::symbol_t *fn = ASRUtils::symbol_get_past_external(x.m_name);
        if (check_external) {
            require(ASR::is_a<ASR::Function_t>(*fn) ||
                    (ASR::is_a<ASR::Variable_t>(*fn) &&
                    ASR::is_a<ASR::FunctionType_t>(*ASRUtils::type_get_past_pointer(ASRUtils::symbol_type(fn)))) ||
                    ASR::is_a<ASR::StructMethodDeclaration_t>(*fn),
                "FunctionCall::m_name must be a Function or Variable with FunctionType");
        }

        if( fn && ASR::is_a<ASR::Function_t>(*fn) ) {
            ASR::Function_t* fn_ = ASR::down_cast<ASR::Function_t>(fn);
            require(fn_->m_return_var != nullptr,
                    "FunctionCall::m_name " + std::string(fn_->m_name) +
                    " must be returning a non-void value.");
            require(!ASRUtils::is_bare_implicit_interface(*fn_),
                    "FunctionCall::m_name " + std::string(fn_->m_name) +
                    " was declared external with no interface; the call must"
                    " reference the signature inferred at this call site.");
            // The call site's result type is what the surrounding expression
            // was typed against; the callee's is what the call actually
            // produces. Where they disagree, the two disagree about the call.
            ASR::ttype_t *returned = typed_expr_type(fn_->m_return_var);
            if (returned && x.m_type &&
                    (ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(returned)) ||
                     ASR::is_a<TraitObjectType_t>(*ASRUtils::extract_type(x.m_type)))) {
                require_id(ASRUtils::is_trait_owner(returned) &&
                        ASRUtils::is_trait_owner(x.m_type),
                    "asr.verify.trait_result.type",
                    "A trait function call must preserve its owning result type");
            }
            if (returned != nullptr && x.m_type != nullptr &&
                    ASRUtils::is_trait_erased(returned)) {
                require_id(trait_erased_type_matches(*fn_, returned, x.m_type,
                        x.m_args, x.n_args),
                    "asr.verify.trait_erased.result",
                    "An erased result has the type its dictionary argument describes");
            } else if (returned != nullptr && x.m_type != nullptr &&
                    !ASRUtils::is_intrinsic_symbol(x.m_name) &&
                    !is_struct_like_type(returned) &&
                    !is_struct_like_type(x.m_type) &&
                    !is_procedure_type(returned) &&
                    !is_procedure_type(x.m_type)) {
                require_id(ASRUtils::check_equal_type(x.m_type, returned,
                        nullptr, type_context(fn_->m_return_var)),
                    "asr.verify.call.result_type_matches_callee",
                    "FunctionCall to '" + std::string(fn_->m_name) +
                    "' has type " + ASRUtils::get_type_code(x.m_type) +
                    ", but the function returns " +
                    ASRUtils::get_type_code(returned));
            }
        }
        verify_args(x);
        verify_frame_actuals(x);
        if (check_string_length_arguments) verify_hidden_string_length_actuals(x);
        visit_ttype(*x.m_type);
    }

    // An interned type is shared by every expression and symbol of that
    // type, so changing it in place would change all of them.
    void visit_ttype(const ttype_t &x) {
        if (x.intern_id != 0 && static_cast<uint32_t>(
                ASR::ttype_intern_hash(&x)) != x.intern_hash) {
            require_with_loc(false,
                "an interned type was changed after it was interned",
                x.base.loc);
        }
        BaseWalkVisitor<VerifyVisitor>::visit_ttype(x);
    }

    void visit_TypeParameter(const TypeParameter_t &x) {
        if (_inside_template) return;
        for (auto *scope = current_symtab; scope; scope = scope->parent) {
            if (scope->asr_owner && ASR::is_a<ASR::symbol_t>(*scope->asr_owner) &&
                    (ASR::is_a<ASR::Requirement_t>(
                        *ASR::down_cast<ASR::symbol_t>(scope->asr_owner)) ||
                     ASR::is_a<ASR::Trait_t>(
                        *ASR::down_cast<ASR::symbol_t>(scope->asr_owner)))) return;
        }
        for (auto *scope = current_symtab; scope; scope = scope->parent) {
            if (!scope->asr_owner || !ASR::is_a<ASR::symbol_t>(*scope->asr_owner)) continue;
            auto *owner = ASR::down_cast<ASR::symbol_t>(scope->asr_owner);
            require_id(!ASR::is_a<ASR::Program_t>(*owner),
                "asr.verify.type_parameter.concrete_executable",
                "A concrete executable cannot contain an unresolved type parameter");
            if (ASR::is_a<ASR::Function_t>(*owner)) {
                require_id(ASRUtils::get_FunctionType(owner)->m_deftype !=
                        ASR::deftypeType::Implementation,
                    "asr.verify.type_parameter.concrete_executable",
                    "A concrete executable cannot contain an unresolved type parameter");
                return;
            }
        }
    }

    void visit_StructType(const StructType_t& x) {
        if (!visited_struct_types[current_symtab].insert(&x).second) {
            return;
        }
        for (size_t i = 0; i < x.n_data_member_types; i++) {
            visit_member_type(*x.m_data_member_types[i]);
        }
    }

    void visit_ArrayConstructor(const ArrayConstructor_t& x) {
        require(ASRUtils::is_array(x.m_type),
            "Type of ArrayConstructor must be an array");
        require_with_loc_id(!ASRUtils::is_trait_erased(x.m_type),
            "asr.verify.trait_erased.temporary",
            "Erased values have no array temporaries", x.base.base.loc);
        if (x.m_struct_var != nullptr) {
            require(ASR::is_a<ASR::Var_t>(*x.m_struct_var),
                "ArrayConstructor::m_struct_vars must be nullptr or var to struct symbol");
        }
        // Every element ends up in one array, so they all have to be the
        // element type the constructor claims. A pass that lowers the
        // constructor builds an assignment per element and asserts on the
        // first one whose type does not match, rather than diagnosing it.
        ASR::ttype_t *element = ASRUtils::type_get_past_array(
            ASRUtils::type_get_past_allocatable_pointer(x.m_type));
        if (element != nullptr && !diagnostics.has_error() &&
                !is_struct_like_type(element) && !is_procedure_type(element)) {
            for (size_t i = 0; i < x.n_args; i++) {
                ASR::ttype_t *arg = typed_expr_type(x.m_args[i]);
                if (arg == nullptr || ASRUtils::is_array(arg)) continue;
                if (is_struct_like_type(arg) || is_procedure_type(arg)) {
                    continue;
                }
                require_with_loc_id(
                    ASRUtils::check_equal_type(arg, element, nullptr, nullptr),
                    "asr.verify.array_constructor.element_type_matches",
                    "ArrayConstructor element " + std::to_string(i + 1) +
                    " has type " + ASRUtils::get_type_code(arg) +
                    ", but the constructor builds an array of " +
                    ASRUtils::get_type_code(element),
                    x.m_args[i]->base.loc);
            }
        }
        BaseWalkVisitor<VerifyVisitor>::visit_ArrayConstructor(x);
    }

    // The number of dummies of `fn`, without the hidden lengths that the
    // string_length_arguments pass adds after them.
    static size_t explicit_dummy_count(const Function_t &fn) {
        size_t n_hidden = count_hidden_string_lengths(fn);
        if (n_hidden == 0 || fn.n_args < n_hidden) {
            return fn.n_args;
        }
        for (size_t i = fn.n_args - n_hidden; i < fn.n_args; i++) {
            if (!ASR::is_a<ASR::Var_t>(*fn.m_args[i])) {
                return fn.n_args;
            }
            ASR::symbol_t *sym = ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::Var_t>(fn.m_args[i])->m_v);
            if (!ASR::is_a<ASR::Variable_t>(*sym) ||
                    !ASR::down_cast<ASR::Variable_t>(sym)->m_value_attr ||
                    !is_hidden_string_length_type(
                        ASR::down_cast<ASR::Variable_t>(sym)->m_type)) {
                return fn.n_args;
            }
        }
        return fn.n_args - n_hidden;
    }

    // The Function a defined output procedure or its callback resolves to:
    // a type-bound procedure is reached through its declaration.
    static ASR::Function_t *dtio_function(ASR::symbol_t *sym) {
        ASR::symbol_t *s = ASRUtils::symbol_get_past_external(sym);
        if (s != nullptr && ASR::is_a<ASR::StructMethodDeclaration_t>(*s)) {
            s = ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::StructMethodDeclaration_t>(s)->m_proc);
        }
        if (s == nullptr || !ASR::is_a<ASR::Function_t>(*s)) return nullptr;
        return ASR::down_cast<ASR::Function_t>(s);
    }

    void visit_StringFormat(const StringFormat_t& x) {
        require(x.m_kind != ASR::string_format_kindType::FormatFortranLeadingBlank
                || x.m_fmt == nullptr,
            "StringFormat::m_fmt must be nil for FormatFortranLeadingBlank");
        verify_trait_erased_operands(x.m_args, x.n_args, "formatting");
        require(x.n_dtio_bindings == 0
                || x.m_kind == ASR::string_format_kindType::FormatFortran
                || x.m_kind == ASR::string_format_kindType::FormatFortranLeadingBlank,
            "StringFormat::m_dtio_bindings must be empty unless the format kind is FormatFortran or FormatFortranLeadingBlank");
        if (x.m_dtio_unit) {
            require(x.n_dtio_bindings > 0,
                "StringFormat::m_dtio_unit must be nil when m_dtio_bindings is empty");
            // A use-associated unit has no type until its module is
            // resolved.
            bool unit_type_known = check_external ||
                !ASR::is_a<ASR::Var_t>(*x.m_dtio_unit) ||
                !ASR::is_a<ASR::ExternalSymbol_t>(
                    *ASR::down_cast<ASR::Var_t>(x.m_dtio_unit)->m_v);
            if (unit_type_known) {
                require(ASRUtils::is_integer(*ASRUtils::expr_type(x.m_dtio_unit))
                        && !ASRUtils::is_array(ASRUtils::expr_type(x.m_dtio_unit)),
                    "StringFormat::m_dtio_unit must be an integer scalar");
            }
            require(ASR::is_a<ASR::Var_t>(*x.m_dtio_unit)
                    || ASR::is_a<ASR::IntegerConstant_t>(*x.m_dtio_unit),
                "StringFormat::m_dtio_unit must be a Var or an IntegerConstant");
        }
        for (size_t i = 0; i < x.n_dtio_bindings; i++) {
            const ASR::dtio_binding_t &b = x.m_dtio_bindings[i];
            require_with_loc(b.m_type_declaration != nullptr && b.m_procedure != nullptr,
                "StringFormat::m_dtio_bindings entries must have a type declaration and a procedure",
                b.loc);
            if (b.m_type_declaration == nullptr || b.m_procedure == nullptr) continue;
            require_with_loc(symtab_in_scope(current_symtab, b.m_procedure),
                "StringFormat::m_dtio_bindings procedure '" +
                    std::string(symbol_name(b.m_procedure)) +
                    "' cannot point outside of its symbol table",
                b.loc);
            if (b.m_callback) {
                require_with_loc(symtab_in_scope(current_symtab, b.m_callback),
                    "StringFormat::m_dtio_bindings callback '" +
                        std::string(symbol_name(b.m_callback)) +
                        "' cannot point outside of its symbol table",
                    b.loc);
            }
            if (check_external) {
                ASR::symbol_t *type_decl = ASRUtils::symbol_get_past_external(
                    b.m_type_declaration);
                require_with_loc(type_decl != nullptr && ASR::is_a<ASR::Struct_t>(*type_decl),
                    "StringFormat::m_dtio_bindings type declaration must be a Struct",
                    b.loc);
                ASR::symbol_t *proc = ASRUtils::symbol_get_past_external(b.m_procedure);
                require_with_loc(proc != nullptr && (ASR::is_a<ASR::Function_t>(*proc)
                        || ASR::is_a<ASR::StructMethodDeclaration_t>(*proc)),
                    "StringFormat::m_dtio_bindings procedure '" +
                        std::string(symbol_name(b.m_procedure)) +
                        "' must be a Function or StructMethodDeclaration",
                    b.loc);
                ASR::Function_t *proc_fn = dtio_function(b.m_procedure);
                require_with_loc(proc_fn != nullptr
                        && explicit_dummy_count(*proc_fn) == 6
                        && proc_fn->m_return_var == nullptr,
                    "StringFormat::m_dtio_bindings procedure '" +
                        std::string(symbol_name(b.m_procedure)) +
                        "' must be a subroutine with six dummy arguments",
                    b.loc);
                if (b.m_callback) {
                    ASR::symbol_t *cb = ASRUtils::symbol_get_past_external(b.m_callback);
                    require_with_loc(cb != nullptr && ASR::is_a<ASR::Function_t>(*cb)
                            && explicit_dummy_count(*ASR::down_cast<ASR::Function_t>(cb)) == 7
                            && ASR::down_cast<ASR::Function_t>(cb)->m_return_var == nullptr,
                        "StringFormat::m_dtio_bindings callback '" +
                            std::string(symbol_name(b.m_callback)) +
                            "' must be a subroutine with seven dummy arguments",
                        b.loc);
                }
                for (size_t j = 0; j < i; j++) {
                    const ASR::dtio_binding_t &prev = x.m_dtio_bindings[j];
                    require_with_loc(prev.m_type_declaration == nullptr
                            || ASRUtils::symbol_get_past_external(prev.m_type_declaration) != type_decl
                            || prev.m_polymorphic != b.m_polymorphic,
                        "StringFormat::m_dtio_bindings has two entries for the same type declaration and polymorphism",
                        b.loc);
                }
            }
            record_subroutine_call_dependencies(b.m_procedure);
        }
        if (check_string_format_array_args) {
            if (x.m_fmt) verify_string_format_array_arg(x.m_fmt);
            for (size_t i = 0; i < x.n_args && !input_formats.count(&x); i++) {
                verify_string_format_array_arg(x.m_args[i]);
            }
        }
        BaseWalkVisitor<VerifyVisitor>::visit_StringFormat(x);
    }

    // After the string_format_array_args pass, the array items of an output
    // statement, and an internal file that is an array, are contiguous data
    // too. An array item of an input statement is defined in place: it is
    // contiguous data, or it is transferred element by element through its
    // descriptor when it is not contiguous by construction. An implied DO
    // loop transfers its items one element at a time.
    void verify_transfer_arrays(ASR::expr_t* unit, ASR::expr_t** values,
            size_t n_values, bool input) {
        if (unit) {
            verify_contiguous_array_data(unit, "data_transfer.internal_file",
                "an internal file that is an array");
        }
        for (size_t i = 0; i < n_values; i++) {
            if (ASR::is_a<ASR::ImpliedDoLoop_t>(*values[i])) continue;
            if (input && ASR::is_a<ASR::StringFormat_t>(*values[i])) {
                ASR::StringFormat_t* sf = ASR::down_cast<ASR::StringFormat_t>(values[i]);
                input_formats.insert(sf);
                verify_transfer_arrays(nullptr, sf->m_args, sf->n_args, input);
                continue;
            }
            ASR::ttype_t* type = ASRUtils::expr_type(values[i]);
            if (input && ASRUtils::is_array(type) && !ASRUtils::is_allocatable(type)) {
                ASR::array_physical_typeType phys = ASRUtils::extract_physical_type(type);
                if (phys == ASR::array_physical_typeType::DescriptorArray ||
                        phys == ASR::array_physical_typeType::AssumedRankArray) {
                    continue;
                }
            }
            verify_contiguous_array_data(values[i], "data_transfer.array_item",
                "an array item of a data transfer statement");
        }
    }

    // After the string_format_array_args pass, an array that a StringFormat
    // formats is its contiguous data, with all its dimensions.
    void verify_string_format_array_arg(ASR::expr_t* arg) {
        verify_contiguous_array_data(arg, "string_format.array_argument",
            "an array argument of StringFormat");
    }

    void verify_contiguous_array_data(ASR::expr_t* arg, const std::string& id,
            const std::string& what) {
        ASR::ttype_t* type = ASRUtils::expr_type(arg);
        if (!ASRUtils::is_array(type)) return;
        require_with_loc_id(ASRUtils::extract_physical_type(type) ==
                ASR::array_physical_typeType::PointerArray,
            "asr.verify." + id + "_not_pointer_array",
            what + " must be a PointerArray after the "
            "string_format_array_args pass", arg->base.loc);
        ASR::dimension_t* dims = nullptr;
        size_t n_dims = ASRUtils::extract_dimensions_from_ttype(type, dims);
        for (size_t i = 0; i < n_dims; i++) {
            require_with_loc_id(dims[i].m_start != nullptr && dims[i].m_length != nullptr,
                "asr.verify." + id + "_dimension_missing",
                what + " must have all its dimensions after the "
                "string_format_array_args pass", arg->base.loc);
        }
    }

    void visit_ArrayConstant(const ArrayConstant_t& x) {
        require(ASRUtils::is_array(x.m_type),
            "Type of ArrayConstant must be an array");

        ASR::ttype_t* inner = ASRUtils::type_get_past_array(x.m_type);
        if (ASRUtils::is_character(*inner)) {
            int64_t len;
            require(ASRUtils::extract_value(ASR::down_cast<ASR::String_t>(inner)->m_len, len), "Constant array of strings should have constant string length");
        }
        int64_t n_data = ASRUtils::get_ArrayConstant_data_size(x.m_type);
        require(n_data == x.m_n_data, "ArrayConstant::m_n_data must match the byte size of the array");
        visit_ttype(*x.m_type);
    }

    void visit_dimension(const dimension_t &x) {
        if (_inside_array_physical_cast_type && !_inside_call
                && !_processing_assumed_rank_array
                && !_processing_unbounded_pointer_array) {
            require_with_loc(x.m_length != nullptr && x.m_start != nullptr,
                    "Dimensions in ArrayPhysicalCast must be present if not inside a call",
                    x.loc);
        }
        // Reset the flag before visiting dimension expressions so that
        // nested types (e.g. the selector's allocatable array type
        // referenced by ArrayBound/ArraySize nodes) are not subject
        // to the ArrayPhysicalCast dimension check.
        bool _inside_array_physical_cast_type_copy = _inside_array_physical_cast_type;
        _inside_array_physical_cast_type = false;
        if (x.m_start) {
            if(check_external){
                require_with_loc(ASRUtils::is_integer(
                    *ASRUtils::expr_type(x.m_start)),
                    "Start dimension must be a signed integer", x.loc);
            }
            visit_expr(*x.m_start);
        }

        if (x.m_length) {
            if(check_external){
                require_with_loc(ASRUtils::is_integer(
                    *ASRUtils::expr_type(x.m_length)),
                    "Length dimension must be a signed integer", x.loc);
            }
            visit_expr(*x.m_length);
        }
        _inside_array_physical_cast_type = _inside_array_physical_cast_type_copy;
    }

    void visit_Integer(const Integer_t &x) {
        if (diagnostics.has_error()) return;
        require_id(
            x.m_kind == 1 || x.m_kind == 2 ||
            x.m_kind == 4 || x.m_kind == 8 || x.m_kind == 16 ||
            x.m_kind >= 1000,
            "asr.verify.type.integer_kind_supported",
            "Integer kind " + std::to_string(x.m_kind) +
                " is not supported");
    }

    void visit_UnsignedInteger(const UnsignedInteger_t &x) {
        if (diagnostics.has_error()) return;
        require_id(
            x.m_kind == 1 || x.m_kind == 2 ||
            x.m_kind == 4 || x.m_kind == 8 || x.m_kind >= 1000,
            "asr.verify.type.unsigned_integer_kind_supported",
            "UnsignedInteger kind " + std::to_string(x.m_kind) +
                " is not supported");
    }

    void visit_Real(const Real_t &x) {
        if (diagnostics.has_error()) return;
        require_id(
            x.m_kind == 4 || x.m_kind == 8 || x.m_kind == 10 ||
                x.m_kind == 16 || x.m_kind >= 1000,
            "asr.verify.type.real_kind_supported",
            "Real kind " + std::to_string(x.m_kind) +
                " is not supported");
    }

    void visit_Complex(const Complex_t &x) {
        if (diagnostics.has_error()) return;
        require_id(
            x.m_kind == 4 || x.m_kind == 8 || x.m_kind == 10 ||
                x.m_kind == 16 || x.m_kind >= 1000,
            "asr.verify.type.complex_kind_supported",
            "Complex kind " + std::to_string(x.m_kind) +
                " is not supported");
    }

    void visit_Logical(const Logical_t &x) {
        if (diagnostics.has_error()) return;
        require_id(
            x.m_kind == 1 || x.m_kind == 2 ||
            x.m_kind == 4 || x.m_kind == 8 || x.m_kind >= 1000,
            "asr.verify.type.logical_kind_supported",
            "Logical kind " + std::to_string(x.m_kind) +
                " is not supported");
    }

    // An assumed rank array has no shape of its own: its rank is only known
    // from the `select rank` block that selects it. An operation on one has
    // no result shape, so the frontend must first pin the rank down with an
    // ArrayPhysicalCast away from AssumedRankArray. Reaching an operation
    // without that cast means the rank was never resolved, and every later
    // stage reads the operand as rank 0.
    void verify_operand_not_assumed_rank(const char *name,
            const char *position, ASR::ttype_t *type, const Location &loc) {
        if (type == nullptr) return;
        require_with_loc_id(
            !ASRUtils::is_assumed_rank_array(type),
            "asr.verify.operation.operand_not_assumed_rank",
            std::string(name) + " " + position + " is an assumed rank "
                "array, which has no known rank; it must be cast to a "
                "descriptor array first",
            loc);
    }

    // An operation combines two operands of one type into a result of that
    // type, and a comparison combines two operands of one type into a
    // logical. The frontend guarantees this by inserting explicit Cast
    // nodes, so a disagreement means the graph came from somewhere that did
    // not, and the backend must not paper over it: LLVM rejects the module
    // it produces from such a node. Array shape is not compared, since an
    // elemental operation legitimately mixes ranks.
    void verify_binary_operands(const char *name, ASR::expr_t *left,
            ASR::expr_t *right, ASR::ttype_t *result, bool is_compare,
            const Location &loc) {
        if (diagnostics.has_error()) return;
        ASR::ttype_t *left_type = typed_expr_type(left);
        ASR::ttype_t *right_type = typed_expr_type(right);
        if (left_type == nullptr || right_type == nullptr) return;
        verify_operand_not_assumed_rank(name, "left operand", left_type, loc);
        verify_operand_not_assumed_rank(name, "right operand", right_type, loc);
        if (diagnostics.has_error()) return;
        if (is_procedure_type(left_type) || is_procedure_type(right_type)
                || is_struct_like_type(left_type)
                || is_struct_like_type(right_type)) {
            return;
        }
        ASR::ttype_t *left_scalar = ASRUtils::type_get_past_array(
            ASRUtils::type_get_past_allocatable_pointer(left_type));
        ASR::ttype_t *right_scalar = ASRUtils::type_get_past_array(
            ASRUtils::type_get_past_allocatable_pointer(right_type));
        // Only a kind disagreement inside one type family is checked. The
        // frontend still emits a few operations whose operands differ in
        // family, such as a real minus an integer, and the backend converts
        // those; a kind disagreement is what it cannot lower.
        if (left_scalar->type != right_scalar->type) return;
        require_with_loc_id(
            ASRUtils::check_equal_type(
                left_scalar, right_scalar, nullptr, nullptr),
            "asr.verify.binary_op.operand_types_match",
            std::string(name) + " operand types " +
                ASRUtils::get_type_code(left_scalar) + " and " +
                ASRUtils::get_type_code(right_scalar) + " do not match",
            loc);
        if (is_compare || result == nullptr) return;
        ASR::ttype_t *result_scalar = ASRUtils::type_get_past_array(
            ASRUtils::type_get_past_allocatable_pointer(result));
        if (left_scalar->type != result_scalar->type) return;
        require_with_loc_id(
            ASRUtils::check_equal_type(
                left_scalar, result_scalar, nullptr, nullptr),
            "asr.verify.binary_op.result_type_matches_operands",
            std::string(name) + " result type " +
                ASRUtils::get_type_code(result_scalar) +
                " does not match operand type " +
                ASRUtils::get_type_code(left_scalar),
            loc);
    }

    void visit_IntegerBinOp(const IntegerBinOp_t &x) {
        verify_binary_operands("IntegerBinOp", x.m_left, x.m_right, x.m_type,
            false, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_IntegerBinOp(x);
    }

    void visit_UnsignedIntegerBinOp(const UnsignedIntegerBinOp_t &x) {
        verify_binary_operands("UnsignedIntegerBinOp", x.m_left, x.m_right, x.m_type,
            false, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_UnsignedIntegerBinOp(x);
    }

    void visit_RealBinOp(const RealBinOp_t &x) {
        verify_binary_operands("RealBinOp", x.m_left, x.m_right, x.m_type,
            false, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_RealBinOp(x);
    }

    void visit_ComplexBinOp(const ComplexBinOp_t &x) {
        verify_binary_operands("ComplexBinOp", x.m_left, x.m_right, x.m_type,
            false, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_ComplexBinOp(x);
    }

    void visit_LogicalBinOp(const LogicalBinOp_t &x) {
        verify_binary_operands("LogicalBinOp", x.m_left, x.m_right, x.m_type,
            false, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_LogicalBinOp(x);
    }

    void visit_IntegerCompare(const IntegerCompare_t &x) {
        verify_binary_operands("IntegerCompare", x.m_left, x.m_right, x.m_type,
            true, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_IntegerCompare(x);
    }

    void visit_UnsignedIntegerCompare(const UnsignedIntegerCompare_t &x) {
        verify_binary_operands("UnsignedIntegerCompare", x.m_left, x.m_right, x.m_type,
            true, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_UnsignedIntegerCompare(x);
    }

    void visit_RealCompare(const RealCompare_t &x) {
        verify_binary_operands("RealCompare", x.m_left, x.m_right, x.m_type,
            true, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_RealCompare(x);
    }

    void visit_ComplexCompare(const ComplexCompare_t &x) {
        verify_binary_operands("ComplexCompare", x.m_left, x.m_right, x.m_type,
            true, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_ComplexCompare(x);
    }

    void visit_LogicalCompare(const LogicalCompare_t &x) {
        verify_binary_operands("LogicalCompare", x.m_left, x.m_right, x.m_type,
            true, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_LogicalCompare(x);
    }

    void verify_unary_operand(const char *name, ASR::expr_t *arg,
            const Location &loc) {
        if (diagnostics.has_error()) return;
        verify_operand_not_assumed_rank(name, "argument",
            typed_expr_type(arg), loc);
    }

    void visit_IntegerUnaryMinus(const IntegerUnaryMinus_t &x) {
        verify_unary_operand("IntegerUnaryMinus", x.m_arg, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_IntegerUnaryMinus(x);
    }

    void visit_UnsignedIntegerUnaryMinus(const UnsignedIntegerUnaryMinus_t &x) {
        verify_unary_operand("UnsignedIntegerUnaryMinus", x.m_arg,
            x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_UnsignedIntegerUnaryMinus(x);
    }

    void visit_RealUnaryMinus(const RealUnaryMinus_t &x) {
        verify_unary_operand("RealUnaryMinus", x.m_arg, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_RealUnaryMinus(x);
    }

    void visit_ComplexUnaryMinus(const ComplexUnaryMinus_t &x) {
        verify_unary_operand("ComplexUnaryMinus", x.m_arg, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_ComplexUnaryMinus(x);
    }

    template <typename T>
    void verify_complex_part(const T &x, const std::string &node_name) {
        if (ASRUtils::is_array(x.m_type)) {
            ASR::ttype_t* arg_type = ASRUtils::expr_type(x.m_arg);
            require_with_loc(ASRUtils::is_array(arg_type),
                node_name + " with array result type must have an array argument",
                x.base.base.loc);
            require_with_loc(
                ASRUtils::extract_physical_type(x.m_type) ==
                    ASR::array_physical_typeType::DescriptorArray,
                node_name + " with array result type must have DescriptorArray physical type",
                x.base.base.loc);
            require_with_loc(
                ASRUtils::extract_physical_type(arg_type) ==
                    ASR::array_physical_typeType::DescriptorArray,
                node_name + " with array result type must have a DescriptorArray argument",
                x.base.base.loc);
        }
    }

    void visit_ComplexRe(const ComplexRe_t &x) {
        verify_complex_part(x, "ComplexRe");
        BaseWalkVisitor<VerifyVisitor>::visit_ComplexRe(x);
    }

    void visit_ComplexIm(const ComplexIm_t &x) {
        verify_complex_part(x, "ComplexIm");
        BaseWalkVisitor<VerifyVisitor>::visit_ComplexIm(x);
    }

    // A StructConstructor's arguments fill the type's members in
    // declaration order, parent members first, and a later pass lowers it
    // into one assignment per member. A type that disagrees with its member
    // therefore surfaces as a broken assignment inside that pass rather than
    // here, so it is checked up front. The pass also indexes the member list
    // positionally, so a count mismatch is a memory error waiting to happen.
    //
    // A StructConstant is lowered directly by the backends, which read each
    // argument as a value of its member, so its arguments must also have
    // the member's rank and shape. A StructConstructor's arguments are
    // assigned, so a scalar argument may still fill an array member.
    void verify_struct_constructor_arguments(const char *node,
            const std::string &id, ASR::symbol_t *dt_sym,
            const ASR::call_arg_t *args, size_t n_args, bool is_constant,
            const Location &loc) {
        ASR::symbol_t *struct_sym = dt_sym == nullptr
            ? nullptr : ASRUtils::symbol_get_past_external(dt_sym);
        if (diagnostics.has_error() || struct_sym == nullptr
                || !ASR::is_a<ASR::Struct_t>(*struct_sym)) {
            return;
        }
        std::vector<ASR::Struct_t*> chain;
        std::set<ASR::Struct_t*> seen;
        ASR::Struct_t *struct_type =
            ASR::down_cast<ASR::Struct_t>(struct_sym);
        while (struct_type != nullptr) {
            require_with_loc_id(seen.insert(struct_type).second,
                id + ".parent_chain_acyclic",
                std::string(node) + " type '" +
                    std::string(struct_type->m_name) +
                    "' has a cyclic parent chain", loc);
            chain.push_back(struct_type);
            if (struct_type->m_parent == nullptr) break;
            ASR::symbol_t *parent = ASRUtils::symbol_get_past_external(
                struct_type->m_parent);
            if (parent == nullptr) {
                // The parent is an external symbol that is not resolved
                // yet (a module file is verified with check_external=false
                // before fix_external_symbols runs), so the inherited
                // members cannot be counted here; the check runs again
                // once external symbols are resolved.
                return;
            }
            if (!ASR::is_a<ASR::Struct_t>(*parent)) {
                break;
            }
            struct_type = ASR::down_cast<ASR::Struct_t>(parent);
        }
        std::vector<ASR::symbol_t*> members;
        for (auto it = chain.rbegin(); it != chain.rend(); it++) {
            for (size_t i = 0; i < (*it)->n_members; i++) {
                members.push_back(
                    (*it)->m_symtab->get_symbol((*it)->m_members[i]));
            }
        }
        require_with_loc_id(members.size() == n_args,
            id + ".argument_count",
            std::string(node) + " has " + std::to_string(n_args) +
                " arguments but the type has " +
                std::to_string(members.size()) + " members", loc);
        if (members.size() != n_args) {
            return;
        }
        for (size_t i = 0; i < n_args; i++) {
            ASR::ttype_t *actual = typed_expr_type(args[i].m_value);
            if (actual == nullptr || members[i] == nullptr
                    || !ASR::is_a<ASR::Variable_t>(*members[i])) {
                continue;
            }
            ASR::ttype_t *declared =
                ASR::down_cast<ASR::Variable_t>(members[i])->m_type;
            if (declared == nullptr) continue;
            std::string member_name = ASRUtils::symbol_name(members[i]);
            const Location &arg_loc = args[i].m_value->base.loc;
            ASR::ttype_t *member_scalar =
                ASRUtils::type_get_past_array(
                    ASRUtils::type_get_past_allocatable_pointer(declared));
            ASR::ttype_t *actual_scalar =
                ASRUtils::type_get_past_array(
                    ASRUtils::type_get_past_allocatable_pointer(actual));
            if (ASR::is_a<ASR::PointerNullConstant_t>(*args[i].m_value)) {
                // A null() argument has the type of its member, so it is a
                // derived type or procedure exactly when the member is.
                require_with_loc_id(
                    is_struct_like_type(member_scalar)
                        == is_struct_like_type(actual_scalar)
                    && is_procedure_type(member_scalar)
                        == is_procedure_type(actual_scalar),
                    id + ".null_argument_type_matches_member",
                    "null() argument type does not match member '" +
                        member_name + "'",
                    arg_loc);
                continue;
            }
            if (is_struct_like_type(member_scalar)
                    || is_procedure_type(member_scalar)
                    || is_struct_like_type(actual_scalar)
                    || is_procedure_type(actual_scalar)) {
                continue;
            }
            require_with_loc_id(
                ASRUtils::check_equal_type(
                    member_scalar, actual_scalar, nullptr, nullptr),
                id + ".argument_type_matches_member",
                std::string(node) + " argument type " +
                    ASRUtils::get_type_code(actual_scalar) +
                    " does not match member '" + member_name +
                    "' of type " + ASRUtils::get_type_code(member_scalar),
                arg_loc);
            if (is_constant && ASR::is_a<ASR::String_t>(*member_scalar)
                    && ASR::is_a<ASR::String_t>(*actual_scalar)) {
                ASR::expr_t *member_len_expr =
                    ASR::down_cast<ASR::String_t>(member_scalar)->m_len;
                ASR::expr_t *actual_len_expr =
                    ASR::down_cast<ASR::String_t>(actual_scalar)->m_len;
                int64_t member_len = 0, actual_len = 0;
                if (member_len_expr != nullptr && actual_len_expr != nullptr
                        && ASRUtils::extract_value(
                            ASRUtils::expr_value(member_len_expr), member_len)
                        && ASRUtils::extract_value(
                            ASRUtils::expr_value(actual_len_expr), actual_len)) {
                    require_with_loc_id(member_len == actual_len,
                        id + ".argument_length_matches_member",
                        std::string(node) + " argument of length " +
                            std::to_string(actual_len) +
                            " does not match member '" + member_name +
                            "' of length " + std::to_string(member_len),
                        arg_loc);
                }
            }
            size_t member_rank = ASRUtils::extract_n_dims_from_ttype(declared);
            size_t actual_rank = ASRUtils::extract_n_dims_from_ttype(actual);
            require_with_loc_id(member_rank == actual_rank
                    || (!is_constant && actual_rank == 0),
                id + ".argument_rank_matches_member",
                std::string(node) + " argument of rank " +
                    std::to_string(actual_rank) + " does not match member '" +
                    member_name + "' of rank " + std::to_string(member_rank),
                arg_loc);
            if (is_constant && member_rank == actual_rank && member_rank > 0) {
                ASR::dimension_t *member_dims = nullptr, *actual_dims = nullptr;
                ASRUtils::extract_dimensions_from_ttype(declared, member_dims);
                ASRUtils::extract_dimensions_from_ttype(actual, actual_dims);
                for (size_t d = 0; d < member_rank; d++) {
                    int64_t member_length = 0, actual_length = 0;
                    if (member_dims[d].m_length == nullptr
                            || actual_dims[d].m_length == nullptr
                            || !ASRUtils::extract_value(ASRUtils::expr_value(
                                member_dims[d].m_length), member_length)
                            || !ASRUtils::extract_value(ASRUtils::expr_value(
                                actual_dims[d].m_length), actual_length)) {
                        continue;
                    }
                    require_with_loc_id(member_length == actual_length,
                        id + ".argument_shape_matches_member",
                        std::string(node) + " argument extent " +
                            std::to_string(actual_length) + " in dimension " +
                            std::to_string(d + 1) + " does not match member '" +
                            member_name + "' extent " +
                            std::to_string(member_length),
                        arg_loc);
                }
            }
        }
    }

    void visit_StructConstructor(const StructConstructor_t &x) {
        verify_struct_constructor_arguments("StructConstructor",
            "asr.verify.struct_constructor", x.m_dt_sym, x.m_args, x.n_args,
            false, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_StructConstructor(x);
    }

    // A type parameter of a parameterized derived type, whose value is
    // known only once the type is instantiated
    bool is_struct_type_parameter(ASR::expr_t *arg) {
        if (!ASR::is_a<ASR::Var_t>(*arg)) return false;
        ASR::symbol_t *sym = ASRUtils::symbol_get_past_external(
            ASR::down_cast<ASR::Var_t>(arg)->m_v);
        if (sym == nullptr || !ASR::is_a<ASR::Variable_t>(*sym)) return false;
        ASR::asr_t *owner =
            ASR::down_cast<ASR::Variable_t>(sym)->m_parent_symtab->asr_owner;
        return owner != nullptr && ASR::is_a<ASR::symbol_t>(*owner)
            && ASR::is_a<ASR::Struct_t>(*ASR::down_cast<ASR::symbol_t>(owner));
    }

    // The backends emit a StructConstant as static data, so each argument
    // must be a constant: a literal, a named constant, or a structure
    // constructor of constants. A variable, such as a temporary created by
    // a pass, cannot be part of static data.
    bool is_struct_constant_argument(ASR::expr_t *arg) {
        if (ASRUtils::is_value_constant(arg)
                || ASRUtils::is_value_constant(ASRUtils::expr_value(arg))
                || is_struct_type_parameter(arg)) {
            return true;
        }
        if (ASR::is_a<ASR::Var_t>(*arg)) {
            ASR::symbol_t *sym = ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::Var_t>(arg)->m_v);
            return sym != nullptr && ASR::is_a<ASR::Variable_t>(*sym)
                && ASR::down_cast<ASR::Variable_t>(sym)->m_storage
                    == ASR::storage_typeType::Parameter;
        }
        if (ASR::is_a<ASR::StructConstructor_t>(*arg)) {
            ASR::StructConstructor_t *sc =
                ASR::down_cast<ASR::StructConstructor_t>(arg);
            for (size_t i = 0; i < sc->n_args; i++) {
                if (sc->m_args[i].m_value != nullptr
                        && !is_struct_constant_argument(sc->m_args[i].m_value)) {
                    return false;
                }
            }
            return true;
        }
        return false;
    }

    void visit_StructConstant(const StructConstant_t &x) {
        // Classifying an argument looks through ExternalSymbol, which is
        // possible only once external symbols are resolved (a module file
        // is verified with check_external=false before that), so the check
        // runs then.
        if (check_external) {
            for (size_t i = 0; i < x.n_args; i++) {
                if (x.m_args[i].m_value == nullptr) continue;
                require_with_loc_id(
                    is_struct_constant_argument(x.m_args[i].m_value),
                    "asr.verify.struct_constant.argument_is_constant",
                    "StructConstant argument " + std::to_string(i + 1)
                        + " is not a constant",
                    x.m_args[i].m_value->base.loc);
            }
        }
        verify_struct_constructor_arguments("StructConstant",
            "asr.verify.struct_constant", x.m_dt_sym, x.m_args, x.n_args,
            true, x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_StructConstant(x);
    }

    // `dim` selects one of the array's dimensions, so a constant outside
    // 1..rank is invalid. The pass that folds these intrinsics indexes
    // `dims[dim - 1]` directly, so an out of range constant reads outside the
    // dimension array and crashes the compiler rather than diagnosing it.
    void verify_dimension_argument(const char *name, ASR::expr_t *array,
            ASR::expr_t *dim, const Location &loc) {
        if (diagnostics.has_error()
                || array == nullptr || dim == nullptr) {
            return;
        }
        // Only a literal dimension over a plain variable is checked. The
        // rank of a general expression, such as the result of `spread`, is
        // not reliably known before the array passes run, and a dimension
        // that is merely constant foldable is not worth guessing at here.
        if (!ASR::is_a<ASR::IntegerConstant_t>(*dim)) return;
        if (!ASR::is_a<ASR::Var_t>(*array)) return;
        ASR::ttype_t *array_type = typed_expr_type(array);
        if (array_type == nullptr) return;
        int rank = ASRUtils::extract_n_dims_from_ttype(array_type);
        if (rank <= 0) return;
        int64_t value = 0;
        if (!ASRUtils::extract_int64_from_constant(dim, value)) {
            require_with_loc_id(
                false,
                "asr.verify.array_dimension.dim_within_rank",
                std::string(name) + " dimension is out of range for an array of rank " +
                    std::to_string(rank),
                loc);
            return;
        }
        require_with_loc_id(
            value >= 1 && value <= rank,
            "asr.verify.array_dimension.dim_within_rank",
            std::string(name) + " dimension " + std::to_string(value) +
                " is out of range for an array of rank " +
                std::to_string(rank),
            loc);
    }

    void visit_ArrayBound(const ArrayBound_t &x) {
        verify_dimension_argument("ArrayBound", x.m_v, x.m_dim,
            x.base.base.loc);
        BaseWalkVisitor<VerifyVisitor>::visit_ArrayBound(x);
    }

    void visit_Array(const Array_t& x) {
        require(!ASR::is_a<ASR::Allocatable_t>(*x.m_type),
            "Allocatable cannot be inside array");
        require_id(!ASR::is_a<TraitErasedType_t>(*x.m_type) ||
                x.m_physical_type == ASR::array_physical_typeType::DescriptorArray,
            "asr.verify.trait_erased.array",
            "An array of erased values is a descriptor of storage its dictionary describes");
        bool _inside_array_physical_cast_type_copy = _inside_array_physical_cast_type;
        _inside_array_physical_cast_type = false;
        visit_ttype(*x.m_type);
        _inside_array_physical_cast_type = _inside_array_physical_cast_type_copy;
        if (x.m_physical_type == ASR::array_physical_typeType::AssumedRankArray) {
            require(x.n_dims == 0, "Assumed-rank arrays must have 0 dimensions");
            return ;
        }
        require(x.n_dims != 0, "Array type cannot have 0 dimensions.")
        require(!ASR::is_a<ASR::Array_t>(*x.m_type), "Array type cannot be nested.")
        // A "StringArraySinglePointer" array is a flat buffer of C characters,
        // so it can only hold strings.
        require(x.m_physical_type != ASR::StringArraySinglePointer ||
            ASRUtils::is_character(*x.m_type),
            "Array with physical type \"StringArraySinglePointer\" must have"
            " a string element type")
        if(ASRUtils::is_character(*x.m_type)){
            require(x.m_physical_type != ASR::FixedSizeArray,
                "Array of strings' physical type shouldn't be \"FixedSizeArray\"")
            // A "StringArraySinglePointer" array is one flat character buffer,
            // so its elements are plain C characters. Pairing it with
            // "DescriptorString" elements describes two different layouts at
            // once, and leaves every consumer to pick one on its own.
            if(x.m_physical_type == ASR::StringArraySinglePointer){
                ASR::String_t* str = ASR::down_cast<ASR::String_t>(
                    ASRUtils::extract_type(x.m_type));
                require(str->m_physical_type == ASR::CChar,
                    "Array of strings with physical type"
                    " \"StringArraySinglePointer\" must have string physical"
                    " type \"CChar\", not \"DescriptorString\"")
            }
            // A descriptor-backed array holds its elements' length in the
            // descriptor, which plain C characters cannot carry.
            if(x.m_physical_type == ASR::DescriptorArray ||
                    x.m_physical_type == ASR::AssumedRankArray){
                ASR::String_t* str = ASR::down_cast<ASR::String_t>(
                    ASRUtils::extract_type(x.m_type));
                require(str->m_physical_type == ASR::DescriptorString,
                    "Array of strings with physical type \"DescriptorArray\""
                    " or \"AssumedRankArray\" must have string physical type"
                    " \"DescriptorString\", not \"CChar\"")
            }
        }
        if(ASRUtils::is_class_type(x.m_type)){
            require(x.m_physical_type != ASR::FixedSizeArray,
                "Array of classes can't be of physical type \"FixedSizeArray\"")
        }
        // A "FixedSizeArray" is stored inline, so its bounds must be known
        // at compile time. The deferred constants of a template have no
        // value until the template is instantiated.
        if (x.m_physical_type == ASR::FixedSizeArray && check_external &&
                !_inside_template) {
            bool constant_dims = true;
            for (size_t i = 0; i < x.n_dims; i++) {
                int64_t value = 0;
                for (ASR::expr_t* bound : {x.m_dims[i].m_start, x.m_dims[i].m_length}) {
                    if (bound == nullptr || !ASRUtils::extract_value(
                            ASRUtils::expr_value(bound), value)) {
                        constant_dims = false;
                    }
                }
            }
            require_id(constant_dims,
                "asr.verify.array.fixed_size_constant_dims",
                "an array with physical type \"FixedSizeArray\" must have"
                " compile-time constant lower bounds and extents")
        }
        _processing_dims = true;
        for (size_t i = 0; i < x.n_dims; i++) {
            visit_dimension(x.m_dims[i]);
        }
        _processing_dims = false;
    }

    // An allocatable or pointer array of unknown rank is an assumed-rank
    // descriptor.
    static bool is_descriptor(const ASR::Array_t* array) {
        return array->m_physical_type == ASR::DescriptorArray ||
            array->m_physical_type == ASR::AssumedRankArray;
    }

    void visit_Pointer(const Pointer_t &x) {
        require(!ASR::is_a<ASR::Allocatable_t>(*x.m_type),
            "Pointer type conflicts with Allocatable type");
        // Pointer association changes the bounds and the strides at run
        // time, so only a descriptor can hold them.
        if (ASR::is_a<ASR::Array_t>(*x.m_type)) {
            require_id(is_descriptor(ASR::down_cast<ASR::Array_t>(x.m_type)),
                "asr.verify.pointer.array_descriptor",
                "a pointer array must have physical type \"DescriptorArray\"")
        }
        if( ASR::is_a<ASR::Array_t>(*x.m_type) ) {
            ASR::Array_t* array_t = ASR::down_cast<ASR::Array_t>(x.m_type);
            for (size_t i = 0; i < array_t->n_dims; i++) {
                require(array_t->m_dims[i].m_length == nullptr,
                        "Array type in pointer must have deferred shape");
            }
        }
        visit_ttype(*x.m_type);
    }

    void visit_Allocatable(const Allocatable_t &x) {
        require(!ASR::is_a<ASR::Pointer_t>(*x.m_type) &&
                !ASR::is_a<ASR::Allocatable_t>(*x.m_type),
            "Allocatable type conflicts with Pointer type");
        // Allocation sets the bounds at run time, so only a descriptor can
        // hold them.
        if (ASR::is_a<ASR::Array_t>(*x.m_type)) {
            require_id(is_descriptor(ASR::down_cast<ASR::Array_t>(x.m_type)),
                "asr.verify.allocatable.array_descriptor",
                "an allocatable array must have physical type \"DescriptorArray\"")
        }
        ASR::dimension_t* m_dims = nullptr;
        size_t n_dims = ASRUtils::extract_dimensions_from_ttype(x.m_type, m_dims);
        for( size_t i = 0; i < n_dims; i++ ) {
            require(m_dims[i].m_length == nullptr,
                "Length of allocatable should be deferred (empty).");
        }
        visit_ttype(*x.m_type);
    }

    void visit_String(const String_t &x){
/*Check the character kind*/
        // A kind of 1000 or more is the placeholder of a kind type parameter
        // in the template of a parameterized derived type.
        require(ASRUtils::is_supported_character_kind(x.m_kind) || x.m_kind >= 1000,
            "String kind must be 1 or 4, found " + std::to_string(x.m_kind));
/*General Check on the length*/ 
        // The length may reference an ExternalSymbol, which cannot be
        // dereferenced before externals are resolved (e.g. during modfile
        // deserialization), so only check it when check_external is set.
        if(x.m_len && check_external){
            require(ASR::is_a<ASR::Integer_t>(*ASRUtils::type_get_past_pointer(
                ASRUtils::type_get_past_allocatable(ASRUtils::expr_type(x.m_len)))),
                "String length must be of type INTEGER,"
                "found " +
                ASRUtils::type_to_str_fortran_expr(ASRUtils::expr_type(x.m_len), x.m_len));
        }
// Check Positive Length
        if(x.m_len && check_external && ASRUtils::is_value_constant(x.m_len)){
            int64_t len{};
            ASRUtils::is_value_constant(x.m_len, len);
            require(len >= 0,
                "String length must be length >= 0\nCurrent length is -> " + std::to_string(len));
        }
/*Check Valid String type state based on the physical type*/
        if (x.m_physical_type == DescriptorString ||
            x.m_physical_type == CChar){
            std::string type_as_str = (x.m_physical_type == DescriptorString) ? "\"DescriptorString\"" : "\"CChar\"";
            if(x.m_len){
                require(x.m_len_kind == ExpressionLength,
                    "String of physical type " +
                    type_as_str +
                    " + existing length => must have length kind of \"ExpressionLength\".")
            } else {
                require(x.m_len_kind == AssumedLength ||
                        x.m_len_kind == DeferredLength ||
                        x.m_len_kind == ImplicitLength ||
                        x.m_len_kind == ExistentialLength,
                    "String of physical type " +
                    type_as_str +
                    " + non-existing length => must have length kind of"
                    " \"AssumedLength\" OR \"DeferredLength\" OR \"ImplicitLength\" OR \"ExistentialLength\".")
            }
        } else {
            throw LCompilersException("PhysicalType not checked (Probably a new physical type).");
        }
/*Check if implicitLength is used correctly*/
        if(x.m_len_kind == ASR::ImplicitLength){
            require(current_expr && ASR::is_a<ASR::StringPhysicalCast_t>(*current_expr),
                "Implicit length kind must appear in StringPhysicalCast expression.");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_String(x);
    }
    void visit_StringPhysicalCast(const StringPhysicalCast_t &x){
        require(x.m_type, "x.m_type cannot be nullptr");
        ASR::ttype_t* cast_type = ASRUtils::type_get_past_allocatable(x.m_type);
        require(ASR::is_a<ASR::String_t>(*cast_type), "StringPhysicalCast should be of string type");
        ASR::String_t* str = ASR::down_cast<ASR::String_t>(cast_type);
        require(ASRUtils::is_string_only(ASRUtils::expr_type(x.m_arg)),
            "StringPhysicalCast argument must be a string");
        require(x.m_old == ASRUtils::get_string_type(
                ASRUtils::expr_type(x.m_arg))->m_physical_type,
            "StringPhysicalCast old physical type must match its argument");
        require(x.m_new == str->m_physical_type,
            "StringPhysicalCast new physical type must match its result");
        require(!str->m_len,
            "StringPhysicalCast return type shouldn't have length "
            "(Length should be implicit).")
        require(str->m_len_kind == ImplicitLength,
            "StringPhysicalCast expression should have length kind of \"ImplicitLength\".")
        BaseWalkVisitor<VerifyVisitor>::visit_StringPhysicalCast(x);
    }
    // A condition of a type parameter belongs to a generic body whose binder
    // has a type set of logical members only.
    template <typename T>
    void verify_type_set_condition(const T &x) {
        if (!check_external) return;
        ASR::ttype_t *type = typed_expr_type(x.m_test);
        if (!type || !ASR::is_a<ASR::TypeParameter_t>(*type)) return;
        ASR::symbol_t *binder = ASRUtils::trait_type_parameter(x.m_test);
        ASR::Trait_t *set = binder ? ASRUtils::trait_parameter_type_set(binder) : nullptr;
        bool all_logical = set != nullptr;
        for (size_t i = 0; all_logical && i < set->n_member_types; i++) {
            all_logical = ASR::is_a<ASR::Logical_t>(*set->m_member_types[i]);
        }
        require_id(all_logical, "asr.verify.type_set.logical_condition",
            "A condition of a type parameter requires a type set of logical members");
    }
    void visit_If(const If_t &x) {
        verify_type_set_condition(x);
        BaseWalkVisitor<VerifyVisitor>::visit_If(x);
    }
    void visit_WhileLoop(const WhileLoop_t &x) {
        verify_type_set_condition(x);
        BaseWalkVisitor<VerifyVisitor>::visit_WhileLoop(x);
    }
    void visit_IfExp(const IfExp_t &x) {
        // Fortran 2023 conditional expression (10.1.2.3) and compiler
        // generated selections both land here. The condition selects one of
        // two arms at run time, so it must be a scalar logical, and both arms
        // must be usable as the result.
        ASR::ttype_t *test_type = typed_expr_type(x.m_test);
        if (test_type != nullptr) {
            require(ASRUtils::is_logical(*test_type),
                "IfExp condition must be logical");
            require(ASRUtils::extract_n_dims_from_ttype(test_type) == 0,
                "IfExp condition must be a scalar");
        }
        ASR::ttype_t *body_type = typed_expr_type(x.m_body);
        ASR::ttype_t *orelse_type = typed_expr_type(x.m_orelse);
        if (body_type != nullptr && orelse_type != nullptr
                && !is_procedure_type(body_type)
                && !is_procedure_type(orelse_type)
                && !is_struct_like_type(body_type)
                && !is_struct_like_type(orelse_type)) {
            require(ASRUtils::check_equal_type(body_type, orelse_type,
                    x.m_body, x.m_orelse),
                "IfExp arms must have the same type and kind, found "
                + ASRUtils::type_to_str_fortran_expr(body_type, x.m_body)
                + " and " + ASRUtils::type_to_str_fortran_expr(orelse_type,
                    x.m_orelse));
            require(ASRUtils::extract_n_dims_from_ttype(body_type)
                    == ASRUtils::extract_n_dims_from_ttype(orelse_type),
                "IfExp arms must have the same rank");
            require(ASRUtils::extract_n_dims_from_ttype(body_type)
                    == ASRUtils::extract_n_dims_from_ttype(x.m_type),
                "IfExp result must have the same rank as its arms");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_IfExp(x);
    }

    void visit_StringSection(const StringSection_t &x){
        require(x.m_start, "StringSection start member must be provided")
        require(x.m_end, "StringSection end member must be provided")
        require(x.m_step, "StringSection step member must be provided")
        // A substring of an array of strings, such as a component of an
        // array of derived-type objects, is an array of the same rank.
        require(ASR::is_a<ASR::String_t>(*ASRUtils::type_get_past_array(x.m_type)),
            "StringSection return type must be a string")
        // x.m_arg may reference an ExternalSymbol, which cannot be
        // dereferenced before externals are resolved (e.g. during modfile
        // deserialization), so only check its rank when check_external is set.
        if (check_external) {
            require(ASRUtils::extract_n_dims_from_ttype(x.m_type) ==
                    ASRUtils::extract_n_dims_from_ttype(ASRUtils::expr_type(x.m_arg)),
                "StringSection must have the rank of its string")
        }
        require(ASRUtils::get_string_type(x.m_type)->m_len, "StringSection's string-return node must have length expression (NOT nullptr)")
        BaseWalkVisitor<VerifyVisitor>::visit_StringSection(x);
    }


    // True for an assumed-rank selector inside its `rank (0)` block, where it
    // is a scalar. The innermost `select rank` block of the selector decides.
    // Inside a procedure, only `Block` (`block` and the blocks of `select
    // rank` and `select type`) and `AssociateBlock` (`associate`) own a
    // scope, so the walk stops at any other owner.
    bool is_rank_zero_selector(ASR::expr_t *expr) {
        if (!ASR::is_a<ASR::Var_t>(*expr) ||
                !ASRUtils::is_assumed_rank_array(ASRUtils::expr_type(expr))) {
            return false;
        }
        ASR::symbol_t *selector = ASRUtils::symbol_get_past_external(
            ASR::down_cast<ASR::Var_t>(expr)->m_v);
        for (SymbolTable *s = current_symtab; s && s->parent && s->asr_owner &&
                ASR::is_a<ASR::symbol_t>(*s->asr_owner); s = s->parent) {
            ASR::symbol_t *block = ASR::down_cast<ASR::symbol_t>(s->asr_owner);
            if (ASR::is_a<ASR::AssociateBlock_t>(*block)) {
                continue;
            }
            if (!ASR::is_a<ASR::Block_t>(*block) || !s->parent->asr_owner ||
                    !ASR::is_a<ASR::symbol_t>(*s->parent->asr_owner)) {
                return false;
            }
            ASR::symbol_t *owner = ASR::down_cast<ASR::symbol_t>(s->parent->asr_owner);
            ASR::stmt_t **body = nullptr;
            size_t n_body = 0;
            if (ASR::is_a<ASR::Function_t>(*owner)) {
                body = ASR::down_cast<ASR::Function_t>(owner)->m_body;
                n_body = ASR::down_cast<ASR::Function_t>(owner)->n_body;
            } else if (ASR::is_a<ASR::Program_t>(*owner)) {
                body = ASR::down_cast<ASR::Program_t>(owner)->m_body;
                n_body = ASR::down_cast<ASR::Program_t>(owner)->n_body;
            } else if (ASR::is_a<ASR::Block_t>(*owner)) {
                body = ASR::down_cast<ASR::Block_t>(owner)->m_body;
                n_body = ASR::down_cast<ASR::Block_t>(owner)->n_body;
            } else if (ASR::is_a<ASR::AssociateBlock_t>(*owner)) {
                body = ASR::down_cast<ASR::AssociateBlock_t>(owner)->m_body;
                n_body = ASR::down_cast<ASR::AssociateBlock_t>(owner)->n_body;
            }
            SelectRankBlockFinder finder(selector, block);
            for (size_t i = 0; i < n_body; i++) {
                finder.visit_stmt(*body[i]);
            }
            if (finder.rank != -1) {
                return finder.rank == 0;
            }
        }
        return false;
    }

    void visit_Allocate(const Allocate_t &x) {
        if(check_external){
            if (x.m_source) {
                reject_implicit_trait_storage(x.m_source, x.m_source->base.loc);
            }
            for( size_t i = 0; i < x.n_args; i++ ) {
                auto *association = ASRUtils::association_variable(x.m_args[i].m_a);
                require_id(!association || association->m_intent != intentType::In,
                    "asr.verify.association.definable",
                    "A read-only data association cannot allocate a subobject");
                reject_implicit_trait_storage(x.m_args[i].m_a, x.base.base.loc);
                require(ASR::is_a<ASR::Allocatable_t>(*ASRUtils::expr_type(x.m_args[i].m_a)) ||
                        ASR::is_a<ASR::Pointer_t>(*ASRUtils::expr_type(x.m_args[i].m_a)),
                    "Allocate should only be called with  Allocatable or Pointer type inputs, found " +
                    std::string(ASRUtils::get_type_code(ASRUtils::expr_type(x.m_args[i].m_a))));
                ASR::ttype_t* alloc_arg_type = x.m_args[i].m_type;
                reject_implicit_trait_type(alloc_arg_type, x.m_args[i].loc);
                if ( alloc_arg_type && ASRUtils::is_struct(*alloc_arg_type) && x.m_args[i].m_sym_subclass != nullptr) {
                    require(ASR::is_a<ASR::Struct_t>(*ASRUtils::symbol_get_past_external(x.m_args[i].m_sym_subclass)),
                        "Allocate::m_sym_subclass must point to a Struct_t when the m_a member is of a type StructType");
                    // A polymorphic entity may only take a dynamic type its
                    // declared type is an ancestor of; anything else could
                    // not be reached through the declared type at all.
                    require_with_loc_id(
                        dynamic_type_is_compatible(
                            x.m_args[i].m_sym_subclass, x.m_args[i].m_a),
                        "asr.verify.allocate.dynamic_type_extends_declared",
                        "Allocate names the dynamic type '" +
                        std::string(ASRUtils::symbol_name(
                            x.m_args[i].m_sym_subclass)) +
                        "', which does not extend the declared type",
                        x.m_args[i].m_a->base.loc);
                }
                // Check Allocating a string OR an array of string with deferred length
                // Not providing length in Allocate statement with non-deferredLength is permissible
                if(!x.m_source &&
                    ASRUtils::is_character(*ASRUtils::expr_type(x.m_args[i].m_a)) && 
                    ASRUtils::get_string_type(ASRUtils::expr_type(x.m_args[i].m_a))->m_len_kind == ASR::DeferredLength){
                    require(x.m_args[i].m_len_expr,
                        "Allocating a variable that's a string of deferred length requires providing a length to allocate with");
                }
            }

            if( x.m_source == nullptr ) {
                for( size_t i = 0; i < x.n_args; i++ ) {
                    if( ASRUtils::is_array(ASRUtils::expr_type(x.m_args[i].m_a)) &&
                            !is_rank_zero_selector(x.m_args[i].m_a) ) {
                        require(x.m_args[i].n_dims > 0,
                            "Allocate for arrays should have dimensions specified, "
                            "found only array variable with no dimensions");
                    }
                }
            }
        }

        BaseWalkVisitor<VerifyVisitor>::visit_Allocate(x);
    }

    void verify_association_definable(expr_t *value) {
        auto *association = ASRUtils::association_variable(value);
        if (association) {
            require_with_loc_id(association->m_intent != intentType::In,
                "asr.verify.association.definable",
                "A read-only construct association cannot appear in a variable definition context",
                value->base.loc);
        }
    }

    void verify_io_item_definable(expr_t *item, bool input) {
        if (!item) return;
        if (ASR::is_a<ImpliedDoLoop_t>(*item)) {
            auto *loop = ASR::down_cast<ImpliedDoLoop_t>(item);
            verify_association_definable(loop->m_var);
            for (size_t i = 0; i < loop->n_values; i++) {
                verify_io_item_definable(loop->m_values[i], input);
            }
        } else if (!input && ASR::is_a<StringFormat_t>(*item)) {
            auto *format = ASR::down_cast<StringFormat_t>(item);
            for (size_t i = 0; i < format->n_args; i++) {
                verify_io_item_definable(format->m_args[i], false);
            }
        } else if (input) {
            verify_association_definable(item);
        }
    }

    void visit_FileRead(const FileRead_t &x) {
        require(x.m_overloaded == nullptr || x.n_values == 0,
            "FileRead::m_values must be empty when m_overloaded is set");
        for (auto *output : {x.m_iostat, x.m_iomsg, x.m_size, x.m_id}) {
            verify_association_definable(output);
        }
        for (size_t i = 0; i < x.n_values; i++) verify_io_item_definable(x.m_values[i], true);
        verify_trait_erased_operands(x.m_values, x.n_values, "input/output");
        if (x.m_nml && check_external) {
            auto *group = ASRUtils::symbol_get_past_external(x.m_nml);
            require(group && ASR::is_a<Namelist_t>(*group), "FileRead requires a namelist group");
            auto *namelist = ASR::down_cast<Namelist_t>(group);
            for (size_t i = 0; i < namelist->n_var_list; i++) {
                auto *variable = ASRUtils::get_variable_from_symbol(
                    ASRUtils::symbol_get_past_external(namelist->m_var_list[i]));
                require_id(!variable || variable->m_storage != storage_typeType::Association ||
                        variable->m_intent != intentType::In,
                    "asr.verify.association.definable",
                    "A read-only construct association cannot be a namelist input item");
            }
        }
        if (check_string_format_array_args && !x.m_overloaded && !x.m_nml) {
            verify_transfer_arrays(x.m_unit, x.m_values, x.n_values, true);
        }
        BaseWalkVisitor<VerifyVisitor>::visit_FileRead(x);
    }

    void visit_FileWrite(const FileWrite_t &x) {
        for (auto *output : {x.m_iostat, x.m_iomsg, x.m_id}) {
            verify_association_definable(output);
        }
        auto *unit_type = typed_expr_type(x.m_unit);
        if (unit_type && ASRUtils::is_character(*unit_type)) verify_association_definable(x.m_unit);
        for (size_t i = 0; i < x.n_values; i++) verify_io_item_definable(x.m_values[i], false);
        verify_trait_erased_operands(x.m_values, x.n_values, "input/output");
        // Formatted output writes derived-type items with defined output
        // through StringFormat::m_dtio_bindings; m_overloaded is only for
        // unformatted output.
        require(!x.m_is_formatted || x.m_overloaded == nullptr,
            "FileWrite::m_overloaded must be nil for formatted output");
        require(x.m_overloaded == nullptr || x.n_values == 0,
            "FileWrite::m_values must be empty when m_overloaded is set");
        // Unformatted output has no record terminator. On an unformatted
        // FileWrite, `end` can only be the empty string: the statement writes
        // a part of a record that a later FileWrite to the same unit
        // completes.
        require(x.m_is_formatted || x.m_end == nullptr ||
            (is_a<StringConstant_t>(*x.m_end) &&
                down_cast<StringConstant_t>(x.m_end)->m_s[0] == '\0'),
            "FileWrite::m_end of unformatted output must be nil or an empty "
            "StringConstant");
        require(x.m_overloaded != nullptr || x.m_iostat == nullptr ||
            ASRUtils::extract_kind_from_ttype_t(
                ASRUtils::type_get_past_pointer(
                    ASRUtils::expr_type(x.m_iostat))) == 4,
            "FileWrite::m_iostat for non-overloaded output must be integer(4)");
        if (check_string_format_array_args && !x.m_overloaded && !x.m_nml) {
            verify_transfer_arrays(x.m_unit, x.m_values, x.n_values, false);
        }
        BaseWalkVisitor<VerifyVisitor>::visit_FileWrite(x);
    }

    void visit_FileInquire(const FileInquire_t &x) {
        for (auto *output : {x.m_iostat, x.m_exist, x.m_opened, x.m_number,
                x.m_named, x.m_name, x.m_access, x.m_sequential, x.m_direct,
                x.m_form, x.m_formatted, x.m_unformatted, x.m_recl, x.m_nextrec,
                x.m_blank, x.m_position, x.m_action, x.m_read, x.m_write,
                x.m_readwrite, x.m_delim, x.m_pad, x.m_flen, x.m_blocksize,
                x.m_convert, x.m_carriagecontrol, x.m_size, x.m_pos, x.m_iolength,
                x.m_decimal, x.m_sign, x.m_encoding, x.m_stream, x.m_iomsg,
                x.m_round, x.m_pending, x.m_asynchronous}) {
            verify_association_definable(output);
        }
        for (size_t i = 0; i < x.n_iolength_vars; i++) {
            verify_io_item_definable(x.m_iolength_vars[i], false);
        }
        if (x.m_size) {
            ASR::ttype_t *type = ASRUtils::expr_type(x.m_size);
            require(ASRUtils::is_integer(*type) && !ASRUtils::is_array(type)
                && ASRUtils::extract_kind_from_ttype_t(type) == 8,
                "FileInquire size must be a scalar integer(8)");
        }
        if (x.m_pos) {
            ASR::ttype_t *type = ASRUtils::expr_type(x.m_pos);
            require(ASRUtils::is_integer(*type) && !ASRUtils::is_array(type)
                && ASRUtils::extract_kind_from_ttype_t(type) == 8,
                "FileInquire pos must be a scalar integer(8)");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_FileInquire(x);
    }

    void visit_FileOpen(const FileOpen_t &x) {
        // NEWUNIT is defined by the preceding explicit call; this node takes
        // the resulting unit number, just like OPEN(UNIT=...).
        verify_association_definable(x.m_iostat);
        verify_association_definable(x.m_iomsg);
        BaseWalkVisitor<VerifyVisitor>::visit_FileOpen(x);
    }

    void visit_FileClose(const FileClose_t &x) {
        verify_association_definable(x.m_iostat);
        verify_association_definable(x.m_iomsg);
        BaseWalkVisitor<VerifyVisitor>::visit_FileClose(x);
    }

    void visit_FileBackspace(const FileBackspace_t &x) {
        verify_association_definable(x.m_iostat);
        verify_association_definable(x.m_iomsg);
        BaseWalkVisitor<VerifyVisitor>::visit_FileBackspace(x);
    }

    void visit_FileRewind(const FileRewind_t &x) {
        verify_association_definable(x.m_iostat);
        verify_association_definable(x.m_iomsg);
        BaseWalkVisitor<VerifyVisitor>::visit_FileRewind(x);
    }

    void visit_FileEndfile(const FileEndfile_t &x) {
        verify_association_definable(x.m_iostat);
        verify_association_definable(x.m_iomsg);
        BaseWalkVisitor<VerifyVisitor>::visit_FileEndfile(x);
    }

    void visit_Flush(const Flush_t &x) {
        verify_association_definable(x.m_iostat);
        verify_association_definable(x.m_iomsg);
        BaseWalkVisitor<VerifyVisitor>::visit_Flush(x);
    }

    void verify_sync_stat_list(const std::string &stmt_name, const Location &loc, ASR::expr_t *stat, ASR::expr_t *errmsg,
            const std::string &stat_name="m_stat", const std::string &errmsg_name="m_errmsg") {
        // stat/errmsg may reference an ExternalSymbol, which cannot be
        // dereferenced before externals are resolved (e.g. during modfile
        // deserialization), so only check their types when check_external is set.
        if (!check_external) return;
        if (stat) {
            ASR::ttype_t *stat_type = ASRUtils::expr_type(stat);
            require_with_loc(!ASRUtils::is_array(stat_type),
                stmt_name + "::" + stat_name + " must be a scalar", loc);
            require_with_loc(ASRUtils::is_integer(*stat_type),
                stmt_name + "::" + stat_name + " must be of integer type, found " +
                ASRUtils::type_to_str_fortran_expr(stat_type, stat), loc);
        }
        if (errmsg) {
            ASR::ttype_t *errmsg_type = ASRUtils::expr_type(errmsg);
            require_with_loc(!ASRUtils::is_array(errmsg_type),
                stmt_name + "::" + errmsg_name + " must be a scalar", loc);
            require_with_loc(ASRUtils::is_character(*errmsg_type),
                stmt_name + "::" + errmsg_name + " must be of string type, found " +
                ASRUtils::type_to_str_fortran_expr(errmsg_type, errmsg), loc);
        }
    }

    void visit_ExplicitDeallocate(const ExplicitDeallocate_t &x) {
        verify_association_deallocation(x);
        verify_trait_deallocation(x);
        verify_sync_stat_list("ExplicitDeallocate", x.base.base.loc, x.m_stat, x.m_errmsg);
        BaseWalkVisitor<VerifyVisitor>::visit_ExplicitDeallocate(x);
    }

    void visit_SyncAll(const SyncAll_t &x) {
        verify_sync_stat_list("SyncAll", x.base.base.loc, x.m_stat, x.m_errmsg);
        BaseWalkVisitor<VerifyVisitor>::visit_SyncAll(x);
    }

    void visit_SyncImages(const SyncImages_t &x) {
        if (check_external && x.m_image_set) {
            ASR::ttype_t *image_set_type = ASRUtils::expr_type(x.m_image_set);
            require(!ASRUtils::is_array(image_set_type) || ASRUtils::extract_n_dims_from_ttype(image_set_type) == 1,
                "SyncImages::m_image_set must be a scalar");
            require(ASRUtils::is_integer(*image_set_type),
                "SyncImages::m_image_set must be of integer type");
        }
        verify_sync_stat_list("SyncImages", x.base.base.loc, x.m_stat, x.m_errmsg);
        BaseWalkVisitor<VerifyVisitor>::visit_SyncImages(x);
    }

    void visit_AtomicAdd(const AtomicAdd_t &x) {
        BaseWalkVisitor<VerifyVisitor>::visit_AtomicAdd(x);
        auto *type = ASRUtils::expr_type(x.m_target);
        auto *increment = ASRUtils::expr_type(x.m_increment);
        if (ASR::is_a<Var_t>(*x.m_target)) {
            auto *sym = ASRUtils::symbol_get_past_external(
                ASR::down_cast<Var_t>(x.m_target)->m_v);
            require(ASR::is_a<Variable_t>(*sym)
                && ASR::down_cast<Variable_t>(sym)->m_intent != ASR::intentType::In
                && ASR::down_cast<Variable_t>(sym)->m_storage != ASR::storage_typeType::Parameter,
                "AtomicAdd target must be writable");
        } else {
            require(ASR::is_a<StructInstanceMember_t>(*x.m_target),
                "AtomicAdd target must be a variable or a structure member");
        }
        require(ASR::is_a<Integer_t>(*type) || ASR::is_a<Real_t>(*type),
            "AtomicAdd target must be a scalar integer or real");
        int kind = ASRUtils::extract_kind_from_ttype_t(type);
        require(kind == 4 || kind == 8, "AtomicAdd target must have kind 4 or 8");
        require(type->type == increment->type &&
            ASRUtils::check_equal_type(type, increment, nullptr, nullptr),
            "AtomicAdd increment must match the target type");
    }

    void visit_SyncMemory(const SyncMemory_t &x) {
        verify_sync_stat_list("SyncMemory", x.base.base.loc, x.m_stat, x.m_errmsg);
        BaseWalkVisitor<VerifyVisitor>::visit_SyncMemory(x);
    }

    void visit_SyncTeam(const SyncTeam_t &x) {
        verify_sync_stat_list("SyncTeam", x.base.base.loc, x.m_stat, x.m_errmsg);
        BaseWalkVisitor<VerifyVisitor>::visit_SyncTeam(x);
    }

    void visit_ChangeTeam(const ChangeTeam_t &x) {
        verify_sync_stat_list("ChangeTeam", x.base.base.loc, x.m_stat, x.m_errmsg);
        verify_sync_stat_list("ChangeTeam", x.base.base.loc, x.m_end_stat, x.m_end_errmsg, "m_end_stat", "m_end_errmsg");
        if (x.n_coarray_associations > 0) {
            ASR::asr_t *owner = current_symtab->asr_owner;
            require(owner != nullptr && ASR::is_a<ASR::symbol_t>(*owner) &&
                    ASR::is_a<ASR::AssociateBlock_t>(*ASR::down_cast<ASR::symbol_t>(owner)),
                "ChangeTeam with coarray associations must be in an AssociateBlock");
        }
        for (size_t i = 0; i < x.n_coarray_associations; i++) {
            const ASR::coarray_association_t &assoc = x.m_coarray_associations[i];
            require(assoc.m_associate_name != nullptr &&
                    ASR::is_a<ASR::Var_t>(*assoc.m_associate_name),
                "ChangeTeam::m_coarray_associations[i].m_associate_name must be a Var");
            ASR::symbol_t *name_sym = ASR::down_cast<ASR::Var_t>(assoc.m_associate_name)->m_v;
            require(ASR::is_a<ASR::Variable_t>(*name_sym) &&
                    ASR::down_cast<ASR::Variable_t>(name_sym)->n_codims > 0 &&
                    ASRUtils::symbol_parent_symtab(name_sym) == current_symtab,
                "ChangeTeam::m_coarray_associations[i].m_associate_name must be a coarray "
                "declared in the AssociateBlock that encloses the ChangeTeam");
            require(assoc.m_selector != nullptr &&
                    ASR::is_a<ASR::Var_t>(*assoc.m_selector),
                "ChangeTeam::m_coarray_associations[i].m_selector must be a Var");
            ASR::symbol_t *selector_sym = ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::Var_t>(assoc.m_selector)->m_v);
            require(ASR::is_a<ASR::Variable_t>(*selector_sym) &&
                    ASR::down_cast<ASR::Variable_t>(selector_sym)->n_codims > 0,
                "ChangeTeam::m_coarray_associations[i].m_selector must be a coarray");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_ChangeTeam(x);
    }

    void visit_FormTeam(const FormTeam_t &x) {
        if (check_external) {
            ASR::ttype_t *team_number_type = ASRUtils::expr_type(x.m_team_number);
            require(!ASRUtils::is_array(team_number_type),
                "FormTeam::m_team_number must be a scalar");
            require(ASRUtils::is_integer(*team_number_type),
                "FormTeam::m_team_number must be of integer type");

            if (x.m_new_index) {
                ASR::ttype_t *new_index_type = ASRUtils::expr_type(x.m_new_index);
                require(!ASRUtils::is_array(new_index_type),
                    "FormTeam::m_new_index must be a scalar");
                require(ASRUtils::is_integer(*new_index_type),
                    "FormTeam::m_new_index must be of integer type");
            }
        }
        verify_sync_stat_list("FormTeam", x.base.base.loc, x.m_stat, x.m_errmsg);
        BaseWalkVisitor<VerifyVisitor>::visit_FormTeam(x);
    }

    // Every counted DO-loop head is normalized when it is created (see
    // ASRUtils::normalize_do_loop_head), so that passes and backends can
    // lower it without inventing variables, increments or casts.
    void verify_do_loop_head(const ASR::do_loop_head_t &head,
            const std::string &node, bool allow_do_forever) {
        if (!allow_do_forever) {
            require_with_loc(head.m_v != nullptr,
                node + "::m_head must have a DO variable", head.loc);
        }
        // The type check needs resolved ExternalSymbols
        if (!check_external) return;
        std::string reason;
        bool normalized = ASRUtils::is_normalized_do_loop_head(head, reason);
        require_with_loc(normalized,
            node + "::m_head is not normalized: " + reason, head.loc);
    }

    void visit_DoLoop(const DoLoop_t &x) {
        verify_do_loop_head(x.m_head, "DoLoop", true);
        BaseWalkVisitor<VerifyVisitor>::visit_DoLoop(x);
    }

    void visit_ForAllSingle(const ForAllSingle_t &x) {
        verify_do_loop_head(x.m_head, "ForAllSingle", false);
        BaseWalkVisitor<VerifyVisitor>::visit_ForAllSingle(x);
    }

    void visit_DoConcurrentLoop(const DoConcurrentLoop_t &x) {
        for ( size_t i = 0; i < x.n_head; i++ ) {
            verify_do_loop_head(x.m_head[i], "DoConcurrentLoop", false);
        }
        for ( size_t i = 0; i < x.n_local; i++ ) {
            require(ASR::is_a<ASR::Var_t>(*x.m_local[i]),
                "DoConcurrentLoop::m_local must be a Var");
        }
        for ( size_t i = 0; i < x.n_shared; i++ ) {
            require(ASR::is_a<ASR::Var_t>(*x.m_shared[i]),
                "DoConcurrentLoop::m_shared must be a Var");
        }
        BaseWalkVisitor<VerifyVisitor>::visit_DoConcurrentLoop(x);
    }

    void visit_OMPRegion(const OMPRegion_t &x) {
        for ( size_t i = 0; i < x.n_clauses; i++ ) {
            ASR::expr_t **vars = nullptr;
            size_t n_vars = 0;
            switch (x.m_clauses[i]->type) {
                case ASR::omp_clauseType::OMPPrivate: {
                    ASR::OMPPrivate_t *c = ASR::down_cast<ASR::OMPPrivate_t>(
                        x.m_clauses[i]);
                    vars = c->m_vars; n_vars = c->n_vars;
                    break;
                }
                case ASR::omp_clauseType::OMPShared: {
                    ASR::OMPShared_t *c = ASR::down_cast<ASR::OMPShared_t>(
                        x.m_clauses[i]);
                    vars = c->m_vars; n_vars = c->n_vars;
                    break;
                }
                case ASR::omp_clauseType::OMPFirstPrivate: {
                    ASR::OMPFirstPrivate_t *c =
                        ASR::down_cast<ASR::OMPFirstPrivate_t>(x.m_clauses[i]);
                    vars = c->m_vars; n_vars = c->n_vars;
                    break;
                }
                case ASR::omp_clauseType::OMPLastPrivate: {
                    ASR::OMPLastPrivate_t *c =
                        ASR::down_cast<ASR::OMPLastPrivate_t>(x.m_clauses[i]);
                    vars = c->m_vars; n_vars = c->n_vars;
                    break;
                }
                case ASR::omp_clauseType::OMPReduction: {
                    ASR::OMPReduction_t *c =
                        ASR::down_cast<ASR::OMPReduction_t>(x.m_clauses[i]);
                    vars = c->m_vars; n_vars = c->n_vars;
                    break;
                }
                case ASR::omp_clauseType::OMPIf: {
                    ASR::OMPIf_t *c =
                        ASR::down_cast<ASR::OMPIf_t>(x.m_clauses[i]);
                    require(c->m_condition != nullptr,
                        "the condition of an OMPIf clause must not be null");
                    ASR::ttype_t *t = ASRUtils::type_get_past_allocatable_pointer(
                        ASRUtils::expr_type(c->m_condition));
                    require(ASR::is_a<ASR::Logical_t>(*t)
                        && !ASRUtils::is_array(t),
                        "the condition of an OMPIf clause must be a "
                        "scalar logical");
                    break;
                }
                case ASR::omp_clauseType::OMPOverwrite: {
                    ASR::OMPOverwrite_t *c =
                        ASR::down_cast<ASR::OMPOverwrite_t>(x.m_clauses[i]);
                    require(x.m_region == ASR::omp_region_typeType::ParallelDo
                        && x.m_exec_target == ASR::exec_targetType::ExecDevice,
                        "OMPOverwrite may only be a clause of a parallel loop "
                        "assigned to the device");
                    ASR::expr_t *a = c->m_array;
                    while (ASR::is_a<ASR::StructInstanceMember_t>(*a)) {
                        a = ASR::down_cast<ASR::StructInstanceMember_t>(a)->m_v;
                    }
                    require(ASR::is_a<ASR::Var_t>(*a)
                        && ASRUtils::is_array(ASRUtils::expr_type(c->m_array)),
                        "the array of an OMPOverwrite clause must be an array "
                        "variable or a component of one");
                    ASR::ttype_t *t = ASRUtils::expr_type(c->m_condition);
                    require(ASR::is_a<ASR::Logical_t>(*t)
                        && !ASRUtils::is_array(t),
                        "the condition of an OMPOverwrite clause must be a "
                        "scalar logical");
                    break;
                }
                case ASR::omp_clauseType::OMPNumThreads: {
                    ASR::OMPNumThreads_t *c =
                        ASR::down_cast<ASR::OMPNumThreads_t>(x.m_clauses[i]);
                    require(c->m_num_threads != nullptr,
                        "OMPNumThreads::m_num_threads must not be null");
                    ASR::ttype_t *t = ASRUtils::type_get_past_allocatable_pointer(
                        ASRUtils::expr_type(c->m_num_threads));
                    require(ASR::is_a<ASR::Integer_t>(*t)
                        && !ASRUtils::is_array(t),
                        "OMPNumThreads::m_num_threads must be a scalar integer");
                    break;
                }
                case ASR::omp_clauseType::OMPSchedule: {
                    ASR::OMPSchedule_t *c =
                        ASR::down_cast<ASR::OMPSchedule_t>(x.m_clauses[i]);
                    if (c->m_chunk_size != nullptr) {
                        ASR::ttype_t *t = ASRUtils::type_get_past_allocatable_pointer(
                            ASRUtils::expr_type(c->m_chunk_size));
                        require(ASR::is_a<ASR::Integer_t>(*t)
                            && !ASRUtils::is_array(t),
                            "OMPSchedule::m_chunk_size must be a scalar integer");
                    }
                    break;
                }
                default: break;
            }
            for ( size_t j = 0; j < n_vars; j++ ) {
                require(ASR::is_a<ASR::Var_t>(*vars[j]),
                    "a variable named by an OMPRegion clause must be a Var");
            }
        }
        BaseWalkVisitor<VerifyVisitor>::visit_OMPRegion(x);
    }

};


} // namespace ASR

ASR::Function_t* declared_module_interface(SymbolTable *tu_scope,
        const char *parent_module, const std::string &name) {
    std::set<std::string> seen;
    while (parent_module != nullptr && tu_scope != nullptr) {
        std::string ancestor = parent_module;
        if (!seen.insert(ancestor).second) return nullptr;
        ASR::symbol_t *sym = tu_scope->resolve_symbol(ancestor);
        if (sym == nullptr || !ASR::is_a<ASR::Module_t>(*sym)) {
            return nullptr;
        }
        ASR::Module_t *m = ASR::down_cast<ASR::Module_t>(sym);
        ASR::symbol_t *declared = m->m_symtab->get_symbol(name);
        if (declared != nullptr && ASR::is_a<ASR::Function_t>(*declared)) {
            ASR::Function_t *f = ASR::down_cast<ASR::Function_t>(declared);
            if (ASRUtils::get_FunctionType(f)->m_deftype ==
                    ASR::deftypeType::Interface) {
                return f;
            }
        } else if (declared != nullptr &&
                ASR::is_a<ASR::GenericProcedure_t>(*declared)) {
            ASR::GenericProcedure_t *gp =
                ASR::down_cast<ASR::GenericProcedure_t>(declared);
            for (size_t i = 0; i < gp->n_procs; i++) {
                if (ASR::is_a<ASR::Function_t>(*gp->m_procs[i])) {
                    ASR::Function_t *f =
                        ASR::down_cast<ASR::Function_t>(gp->m_procs[i]);
                    if (f->m_symtab->parent == m->m_symtab &&
                            std::string(f->m_name) == name &&
                            ASRUtils::get_FunctionType(f)->m_deftype ==
                                ASR::deftypeType::Interface) {
                        return f;
                    }
                }
            }
        }
        parent_module = m->m_parent_module;
    }
    return nullptr;
}

bool asr_verify(const ASR::TranslationUnit_t &unit,
            const ASRVerifyOptions &options,
            diag::Diagnostics &diagnostics) {
    ASR::VerifyVisitor v(options.check_external, diagnostics);
    v.check_string_length_arguments = options.string_length_arguments;
    v.check_string_format_array_args = options.string_format_array_args;
    v.check_intrinsic_function = options.intrinsic_function;
    v.skip_bodies_defined_elsewhere = options.skip_bodies_defined_elsewhere;
    v.check_nested_vars = options.nested_vars;
    try {
        v.visit_TranslationUnit(unit);
    } catch (const ASRUtils::VerifyAbort &) {
        LCOMPILERS_ASSERT(diagnostics.has_error())
        return false;
    }
    if (options.require_main_program) {
        const ASR::Program_t *main_program = nullptr;
        for (const auto &item : unit.m_symtab->get_scope()) {
            if (!ASR::is_a<ASR::Program_t>(*item.second)) {
                continue;
            }
            if (main_program != nullptr) {
                diagnostics.message_label(
                    "standalone ASR must contain exactly one main program",
                    {item.second->base.loc}, "second main program",
                    diag::Level::Error, diag::Stage::ASRVerify,
                    "asr.verify.translation_unit.multiple_main_programs");
                return false;
            }
            main_program = ASR::down_cast<ASR::Program_t>(item.second);
        }
        if (main_program == nullptr) {
            diagnostics.message_label(
                "standalone ASR must contain exactly one main program",
                {unit.base.base.loc}, "main program is missing",
                diag::Level::Error, diag::Stage::ASRVerify,
                "asr.verify.translation_unit.main_program_missing");
            return false;
        }
    }
    return true;
}

bool asr_verify(const ASR::TranslationUnit_t &unit, bool check_external,
            diag::Diagnostics &diagnostics) {
    ASRVerifyOptions options;
    options.check_external = check_external;
    return asr_verify(unit, options, diagnostics);
}

} // namespace LCompilers
