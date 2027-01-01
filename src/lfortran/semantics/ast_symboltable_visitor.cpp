#include "libasr/assert.h"
#include <iostream>
#include <map>
#include <string>
#include <cmath>
#include <cstring>
#include <exception>
#include <type_traits>
#include <lfortran/ast.h>
#include <lfortran/ast_kind.h>
#include <libasr/asr.h>
#include <libasr/asr_utils.h>
#include <libasr/asr_verify.h>
#include <libasr/exception.h>
#include <lfortran/semantics/asr_implicit_cast_rules.h>
#include <lfortran/semantics/ast_common_visitor.h>
#include <lfortran/semantics/ast_to_asr.h>
#include <lfortran/semantics/trait_procedures.h>
#include <lfortran/semantics/generic_types.h>
#include <lfortran/semantics/elemental_checks.h>
#include <lfortran/semantics/pure_checks.h>
#include <lfortran/parser/parser_stype.h>
#include <libasr/string_utils.h>
#include <lfortran/utils.h>
#include <libasr/utils.h>
#include <libasr/pass/gpu_decline.h>
#include <libasr/pass/instantiate_template.h>

namespace LCompilers::LFortran {

class SymbolTableVisitor : public CommonVisitor<SymbolTableVisitor> {
public:
    std::map<SymbolTable*, std::vector<const AST::Implements_t*>>
        pending_trait_implementations;
    // Implements statements without traits, whose procedures become the
    // type's own bindings once the declarations of their unit are complete.
    std::map<SymbolTable*, std::vector<const AST::Implements_t*>>
        pending_inherent_implements;
    std::map<SymbolTable*, std::vector<ASR::Struct_t*>>
        pending_type_adoptions;
    std::set<SymbolTable*> invalid_type_adoption_scopes;
    struct ClassProcInfo {
        std::string name;
        Location loc;
        ASR::accessType access = ASR::accessType::Public;
    };
    // Type bound procedure bindings are collected while the specification part
    // of a program unit is visited and are turned into symbols once that unit
    // is complete. A nested program unit must not consume the bindings of its
    // host, so this guard sets the host's bindings aside for the duration of
    // the nested unit and puts them back afterwards.
    struct ClassProcedureScope {
        SymbolTableVisitor &v;
        std::map<std::string, std::map<std::string,
            std::map<std::string, ClassProcInfo>>> class_procedures;
        std::map<std::string, std::map<std::string,
            std::map<std::string, Location>>> class_deferred_procedures;

        ClassProcedureScope(SymbolTableVisitor &v_) : v(v_) {
            class_procedures.swap(v.class_procedures);
            class_deferred_procedures.swap(v.class_deferred_procedures);
        }

        ~ClassProcedureScope() {
            class_procedures.swap(v.class_procedures);
            class_deferred_procedures.swap(v.class_deferred_procedures);
        }
    };
    // The same for the generic bindings. Those of the derived types of a
    // procedure are set aside until its program unit is complete.
    struct GenericClassProcedureScope {
        SymbolTableVisitor &v;
        std::map<std::string, std::map<std::string,
            std::vector<std::string>>> generic_class_procedures;
        std::map<std::string, std::map<std::string,
            ASR::accessType>> generic_class_procedure_access;

        GenericClassProcedureScope(SymbolTableVisitor &v_) : v(v_) {
            generic_class_procedures.swap(v.generic_class_procedures);
            generic_class_procedure_access.swap(
                v.generic_class_procedure_access);
        }

        ~GenericClassProcedureScope() {
            generic_class_procedures.swap(v.generic_class_procedures);
            generic_class_procedure_access.swap(
                v.generic_class_procedure_access);
        }
    };
    // The procedures given to procedure pointer components of a host that
    // cannot be checked yet are checked once the host is complete. A nested
    // template checks its own once it is complete, so this guard sets the
    // host's aside for the duration of the template. Afterwards it puts them
    // back, together with those of the template that still wait for a
    // procedure or an interface of the host.
    struct DeferredProcedureComponentValueScope {
        SymbolTableVisitor &v;
        std::vector<DeferredProcedureComponentValue> values;

        DeferredProcedureComponentValueScope(SymbolTableVisitor &v_) : v(v_) {
            values.swap(v.deferred_procedure_component_values);
        }

        ~DeferredProcedureComponentValueScope() {
            values.insert(values.end(),
                v.deferred_procedure_component_values.begin(),
                v.deferred_procedure_component_values.end());
            values.swap(v.deferred_procedure_component_values);
        }
    };
    // A statement that declares a deferred argument is only valid in a scoping
    // unit that has a deferred-argument list -- a requirement, a template or a
    // templated procedure -- and may only declare one of those arguments. That
    // covers DEFERRED TYPE (C1613, J3/26-007r1 16.4.1.2) and DEFERRED PROCEDURE
    // (C1622, 16.4.1.4). This guard records the list (and the name of the
    // scoping unit that owns it) while such a unit is visited, and restores the
    // enclosing unit's list afterwards. A nested scoping unit that has no
    // deferred arguments of its own therefore gets an empty list, not its
    // host's.
    struct DeferredArgScope {
        SymbolTableVisitor &v;
        std::vector<std::string> args;
        std::string owner;
        bool has_args;

        DeferredArgScope(SymbolTableVisitor &v_, const std::string &owner_,
                const std::vector<std::string> &args_, bool has_args_) : v(v_) {
            args.swap(v.deferred_args);
            owner.swap(v.deferred_args_owner);
            has_args = v.has_deferred_args;
            v.deferred_args = args_;
            v.deferred_args_owner = owner_;
            v.has_deferred_args = has_args_;
        }

        ~DeferredArgScope() {
            v.deferred_args.swap(args);
            v.deferred_args_owner.swap(owner);
            v.has_deferred_args = has_args;
        }
    };

    // Which kind of scoping unit's specification part is being visited. It
    // cannot be read back from `current_scope->asr_owner`: a Program, a
    // Template, a Function and a Subroutine symbol is only created once its
    // specification part has been visited, so its symbol table still has no
    // owner while that part is being built, and a main program, a nested
    // template and a subprogram are indistinguishable there. Track it
    // explicitly instead, with a guard that restores the enclosing kind even
    // when a diagnostic aborts the visit. C1601 (16.1.1) needs it to place a
    // TEMPLATE construct and C1636 (16.6.1) to place a REQUIREMENT construct.
    enum class ScopingUnitKind {
        Other, Module, Submodule, Program, Template,
    };

    // Restores `is_requirement` on the way out, including when a diagnostic
    // aborts the visit part way through. Without it a requirement rejected
    // under --continue-compilation leaves the flag set, and the next scoping
    // unit is then checked as if it were still inside that requirement.
    struct RequirementScope {
        SymbolTableVisitor &v;
        bool enclosing;

        RequirementScope(SymbolTableVisitor &v_) : v(v_) {
            enclosing = v.is_requirement;
            v.is_requirement = true;
        }

        ~RequirementScope() {
            v.is_requirement = enclosing;
        }
    };

    struct ScopingUnitScope {
        SymbolTableVisitor &v;
        ScopingUnitKind enclosing;

        ScopingUnitScope(SymbolTableVisitor &v_, ScopingUnitKind kind) : v(v_) {
            enclosing = v.scoping_unit_kind;
            v.scoping_unit_kind = kind;
        }

        ~ScopingUnitScope() {
            v.scoping_unit_kind = enclosing;
        }
    };
    ScopingUnitKind scoping_unit_kind = ScopingUnitKind::Other;

    bool type_adoption_allowed() {
        return scoping_unit_kind == ScopingUnitKind::Module ||
            scoping_unit_kind == ScopingUnitKind::Program;
    }

    void defer_type_adoption(SymbolTable *scope, ASR::Struct_t *type) {
        pending_type_adoptions[scope].push_back(type);
    }

    struct ProcedureScopeRecovery {
        SymbolTableVisitor &visitor;
        SymbolTable *scope;
        std::vector<std::string> arguments;
        int exceptions;
        bool checking_traits = false;

        ProcedureScopeRecovery(SymbolTableVisitor &v)
            : visitor(v), scope(v.current_scope), arguments(v.current_procedure_args),
              exceptions(std::uncaught_exceptions()) {}

        ~ProcedureScopeRecovery() {
            if (checking_traits && std::uncaught_exceptions() > exceptions) {
                visitor.current_scope = scope;
                visitor.current_procedure_args = std::move(arguments);
            }
        }
    };
    // Tracks whether an IMPLICIT NONE statement is in effect in the scoping
    // unit being visited. A scoping unit without IMPLICIT statements keeps
    // the value of its host, except an interface body, which does not
    // inherit the implicit typing rules of its host.
    struct ImplicitNoneScope {
        SymbolTableVisitor &v;
        bool enclosing;
        ImplicitNoneExternalScope external_scope;

        ImplicitNoneScope(SymbolTableVisitor &v_, AST::decl_stmt_t **items,
                size_t n_items)
                : v(v_), external_scope(v_, items, n_items, !v_.is_interface) {
            enclosing = v.implicit_none_in_effect;
            if (AST::count_kind(items, n_items, AST::DeclStmtKind::Implicit) > 0) {
                v.implicit_none_in_effect = false;
                for (size_t i = 0; i < n_items; i++) {
                    if (AST::is_a<AST::ImplicitNone_t>(*items[i])) {
                        v.implicit_none_in_effect = true;
                    }
                }
            } else if (v.is_interface) {
                v.implicit_none_in_effect = false;
            }
        }

        ~ImplicitNoneScope() {
            v.implicit_none_in_effect = enclosing;
        }
    };

    // Declare an undeclared dummy argument: a dummy only referenced in a CALL
    // statement is a dummy subroutine (which needs no type even under
    // IMPLICIT NONE); otherwise apply implicit typing if active, or report
    // that the dummy argument is not defined. Returns false when continuing
    // compilation after an error.
    bool declare_undeclared_dummy_arg(const std::string &arg_s,
            const Location &loc, uint32_t refs_scope_counter,
            bool allow_continue_compilation) {
        auto sub_refs = subroutine_call_references.find(refs_scope_counter);
        bool called_as_subroutine = (sub_refs != subroutine_call_references.end()
            && sub_refs->second.count(arg_s) > 0);
        if (called_as_subroutine && compiler_options.implicit_interface) {
            check_implicit_none_external(arg_s, nullptr, loc);
            SymbolTable *fn_scope = al.make_new<SymbolTable>(current_scope);
            ASR::asr_t *fn_asr = ASRUtils::make_Function_t_util(
                al, loc, fn_scope, s2c(al, arg_s),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr,
                ASR::abiType::Source, ASR::accessType::Public,
                ASR::deftypeType::ImplicitInterface, nullptr, false, false,
                false, false, false, nullptr, 0, false, false, false);
            if (assgnd_presence.count(arg_s)
                    && assgnd_presence[arg_s] == ASR::presenceType::Optional) {
                make_optional_procedure_dummy(arg_s,
                    ASR::down_cast2<ASR::Function_t>(fn_asr), loc);
            } else {
                current_scope->add_symbol(arg_s,
                    ASR::down_cast<ASR::symbol_t>(fn_asr));
            }
            return true;
        }
        if (compiler_options.implicit_typing) {
            ASR::ttype_t *t = implicit_dictionary[std::string(1, arg_s[0])];
            if (t != nullptr) {
                declare_implicit_variable2(loc, arg_s,
                    ASRUtils::intent_unspecified, t);
                return true;
            }
        }
        if (called_as_subroutine) {
            diag.add(diag::Diagnostic(
                "function interface must be specified explicitly; you can enable implicit interfaces with `--implicit-interface`",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {loc})}));
            if (allow_continue_compilation && compiler_options.continue_compilation) {
                incomplete_procedures.insert(current_scope);
                return false;
            }
            throw SemanticAbort();
        }
        diag.add(diag::Diagnostic(
            "Dummy argument '" + arg_s + "' not defined",
            diag::Level::Error, diag::Stage::Semantic, {
                diag::Label("", {loc})}));
        if (allow_continue_compilation && compiler_options.continue_compilation) {
            incomplete_procedures.insert(current_scope);
            return false;
        }
        throw SemanticAbort();
    }
    // Names of the symbols an INSTANTIATE statement adds to the specification
    // part of the module being visited. They are entities of that module, so
    // their accessibility comes from its PUBLIC/PRIVATE statements, which are
    // only known once the whole specification part has been visited.
    std::vector<std::string> module_instantiated_symbols;
    // Marks a template construct or a templated procedure, so that the
    // restrictions of clause 16.3 also apply to every scoping unit nested in
    // it. The enclosing value is restored on exit, including when a diagnostic
    // aborts the visit, so a template does not leak the state into the program
    // units that follow it.
    struct TemplateDefinitionScope {
        SymbolTableVisitor &v;
        bool enclosing;

        TemplateDefinitionScope(SymbolTableVisitor &v_, bool is_definition) : v(v_) {
            enclosing = v.in_template_definition;
            v.in_template_definition = v.in_template_definition || is_definition;
        }

        ~TemplateDefinitionScope() {
            v.in_template_definition = enclosing;
        }
    };
    // Operator interfaces are collected while the specification part of a
    // scoping unit is visited and become CustomOperator symbols of that unit
    // once it is complete. A requirement, a template or a templated procedure
    // adds the operators it declares to its own scope, so this guard sets the
    // host's pending operators (intrinsic and defined) aside while it is
    // visited and puts them back afterwards.
    struct OperatorProcedureScope {
        SymbolTableVisitor &v;
        bool active;
        std::map<std::string, std::vector<GenericSpecific>> overloaded_op_procs;
        std::map<std::string, std::vector<GenericSpecific>> defined_op_procs;

        OperatorProcedureScope(SymbolTableVisitor &v_, bool active_=true)
                : v(v_), active(active_) {
            if (!active) return;
            overloaded_op_procs.swap(v.overloaded_op_procs);
            defined_op_procs.swap(v.defined_op_procs);
        }

        ~OperatorProcedureScope() {
            if (!active) return;
            overloaded_op_procs.swap(v.overloaded_op_procs);
            defined_op_procs.swap(v.defined_op_procs);
        }
    };
    // Gives a requirement or a template its own state while it is visited: a
    // new symbol table nested in the current scope, and empty lists of
    // pending operator (intrinsic and defined) and assignment interfaces. The
    // enclosing unit's scope, procedure arguments, pending interfaces, default
    // accessibility and `is_template` are restored on the way out, including
    // when a diagnostic aborts the visit. Without it a requirement or a
    // template rejected under --continue-compilation leaves the rest of the
    // enclosing module to be added to its discarded symbol table, or the
    // module loses its operator interfaces.
    struct TemplateLocalStateScope {
        SymbolTableVisitor &v;
        SymbolTable *enclosing;
        std::vector<std::string> enclosing_procedure_args;
        OperatorProcedureScope operator_procedures;
        std::vector<std::pair<std::string, Location>>
            enclosing_assgn_proc_names_locations;
        ASR::accessType enclosing_dflt_access;
        bool enclosing_is_template;

        TemplateLocalStateScope(SymbolTableVisitor &v_) : v(v_),
                enclosing(v_.current_scope),
                enclosing_procedure_args(v_.current_procedure_args),
                operator_procedures(v_),
                enclosing_dflt_access(v_.dflt_access),
                enclosing_is_template(v_.is_template) {
            v.current_scope = v.al.make_new<SymbolTable>(enclosing);
            enclosing_assgn_proc_names_locations.swap(
                v.assgn_proc_names_locations);
        }

        ~TemplateLocalStateScope() {
            v.current_scope = enclosing;
            v.current_procedure_args.swap(enclosing_procedure_args);
            v.assgn_proc_names_locations.swap(
                enclosing_assgn_proc_names_locations);
            v.dflt_access = enclosing_dflt_access;
            v.is_template = enclosing_is_template;
        }
    };
    SymbolTable *global_scope;
    std::map<std::string, std::map<std::string, std::vector<std::string>>> generic_class_procedures;
    // The accessibility of the generic bindings named by a generic-name.
    std::map<std::string, std::map<std::string, ASR::accessType>> generic_class_procedure_access;
    // The specific procedures of the operator interface blocks, by operator,
    // with the scope of each block (see GenericSpecific).
    std::map<std::string, std::vector<GenericSpecific>> overloaded_op_procs;
    std::map<std::string, std::vector<GenericSpecific>> defined_op_procs;
    std::map<std::string, std::map<std::string, std::map<std::string, ClassProcInfo>>> class_procedures;
    // The default accessibility of the bindings of the derived type being
    // visited, changed by a `private` statement in its type-bound part.
    ASR::accessType binding_dflt_access = ASR::accessType::Public;
    std::map<std::string, std::map<std::string, std::map<std::string, Location>>> class_deferred_procedures;
    std::vector<std::pair<std::string, Location>> assgn_proc_names_locations;
    std::vector<std::pair<std::string,Location>> simd_variables;

    struct PendingIgnoreTkr {
        std::string name; // empty means bare `!dir$ ignore_tkr` (all dummies)
        bool type = false;
        bool kind = false;
        bool rank = false;
        bool device = false;
        bool contiguous = false;
        bool unsupported_p = false;
        Location loc;
    };
    bool allow_ignore_tkr_directives = false;
    bool seen_executable_stmt_for_ignore_tkr = false;
    std::vector<PendingIgnoreTkr> pending_ignore_tkr;

    struct IgnoreTkrScope {
        SymbolTableVisitor &v;
        bool prev_allow;
        bool prev_seen_exec;
        std::vector<PendingIgnoreTkr> prev_pending;
        IgnoreTkrScope(SymbolTableVisitor &v_, bool allow)
            : v(v_), prev_allow(v_.allow_ignore_tkr_directives),
              prev_seen_exec(v_.seen_executable_stmt_for_ignore_tkr),
              prev_pending(std::move(v_.pending_ignore_tkr)) {
            v.allow_ignore_tkr_directives = allow;
            v.seen_executable_stmt_for_ignore_tkr = false;
            v.pending_ignore_tkr.clear();
        }
        ~IgnoreTkrScope() {
            v.allow_ignore_tkr_directives = prev_allow;
            v.seen_executable_stmt_for_ignore_tkr = prev_seen_exec;
            v.pending_ignore_tkr = std::move(prev_pending);
        }
    };

    static bool is_valid_fortran_ident(const std::string &s) {
        if (s.empty()) return false;
        if (!std::isalpha(static_cast<unsigned char>(s[0]))) return false;
        for (size_t i = 1; i < s.size(); i++) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if (!std::isalnum(c) && c != '_') return false;
        }
        return true;
    }

    static std::string trim_ws(const std::string &s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\v' || s[a] == '\r')) a++;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\v' || s[b - 1] == '\r')) b--;
        return s.substr(a, b - a);
    }

    void parse_gcc_no_arg_check_directive(const std::string &text, const Location &loc) {
        std::string t = trim_ws(text);
        size_t pos = 10;
        while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t')) pos++;
        size_t dcolon = t.find("::", pos);
        if (dcolon == std::string::npos) {
            diag.add(diag::Diagnostic(
                "expected `::` in `attributes no_arg_check` directive",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
            throw SemanticAbort();
        }
        std::string names_part = trim_ws(t.substr(dcolon + 2));
        if (names_part.empty()) {
            diag.add(diag::Diagnostic(
                "expected dummy argument name(s) after `::` in `attributes no_arg_check` directive",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
            throw SemanticAbort();
        }
        size_t i = 0;
        while (true) {
            size_t comma = names_part.find(',', i);
            std::string tok = trim_ws(comma == std::string::npos
                ? names_part.substr(i)
                : names_part.substr(i, comma - i));
            if (!is_valid_fortran_ident(tok)) {
                diag.add(diag::Diagnostic(
                    "expected dummy argument name in `attributes no_arg_check` directive",
                    diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
                throw SemanticAbort();
            }
            PendingIgnoreTkr item;
            item.name = to_lower(tok);
            item.type = true;
            item.kind = true;
            item.rank = true;
            item.device = false;
            item.contiguous = false;
            item.loc = loc;
            pending_ignore_tkr.push_back(item);
            if (comma == std::string::npos) break;
            i = comma + 1;
        }
    }

    void parse_dir_ignore_tkr_directive(const std::string &text, const Location &loc) {
        std::string t = trim_ws(text);
        size_t pos = 10;
        while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t')) pos++;
        if (pos >= t.size()) {
            PendingIgnoreTkr item;
            item.name = "";
            item.type = true;
            item.kind = true;
            item.rank = true;
            item.device = true;
            item.contiguous = false;
            item.loc = loc;
            pending_ignore_tkr.push_back(item);
            return;
        }
        if (pos + 1 < t.size() && t[pos] == ':' && t[pos + 1] == ':') {
            diag.add(diag::Diagnostic(
                "unexpected `::` in `ignore_tkr` directive",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
            throw SemanticAbort();
        }
        while (true) {
            while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t')) pos++;
            if (pos >= t.size()) {
                diag.add(diag::Diagnostic(
                    "expected dummy argument name in `ignore_tkr` directive",
                    diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
                throw SemanticAbort();
            }
            bool t_f = true, k_f = true, r_f = true, d_f = true, c_f = false, p_f = false;
            if (t[pos] == '(') {
                pos++;
                t_f = k_f = r_f = d_f = c_f = p_f = false;
                size_t close = t.find(')', pos);
                if (close == std::string::npos) {
                    diag.add(diag::Diagnostic(
                        "missing `)` in `ignore_tkr` directive",
                        diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
                    throw SemanticAbort();
                }
                int letter_count = 0;
                for (size_t j = pos; j < close; j++) {
                    char ch = t[j];
                    if (ch == ' ' || ch == '\t') continue;
                    letter_count++;
                    char low = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    if (low == 't') {
                        t_f = true;
                    } else if (low == 'k') {
                        k_f = true;
                    } else if (low == 'r') {
                        r_f = true;
                    } else if (low == 'd') {
                        d_f = true;
                    } else if (low == 'm') {
                        d_f = true;
                    } else if (low == 'c') {
                        c_f = true;
                    } else if (low == 'p') {
                        p_f = true;
                    } else if (low == 'a') {
                        t_f = k_f = r_f = d_f = true;
                    } else {
                        diag.add(diag::Diagnostic(
                            "unknown `ignore_tkr` letter `" + std::string(1, ch) + "`",
                            diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
                        throw SemanticAbort();
                    }
                }
                if (letter_count == 0) {
                    diag.add(diag::Diagnostic(
                        "empty `()` in `ignore_tkr` directive",
                        diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
                    throw SemanticAbort();
                }
                pos = close + 1;
                while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t')) pos++;
            }
            size_t name_start = pos;
            while (pos < t.size() && (std::isalnum(static_cast<unsigned char>(t[pos])) || t[pos] == '_')) {
                pos++;
            }
            std::string name = t.substr(name_start, pos - name_start);
            if (!is_valid_fortran_ident(name)) {
                diag.add(diag::Diagnostic(
                    "expected dummy argument name in `ignore_tkr` directive",
                    diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
                throw SemanticAbort();
            }
            PendingIgnoreTkr item;
            item.name = to_lower(name);
            item.type = t_f;
            item.kind = k_f;
            item.rank = r_f;
            item.device = d_f;
            item.contiguous = c_f;
            item.unsupported_p = p_f;
            item.loc = loc;
            pending_ignore_tkr.push_back(item);
            while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t')) pos++;
            if (pos >= t.size()) break;
            if (t[pos] == ',') {
                pos++;
                continue;
            }
            diag.add(diag::Diagnostic(
                "unexpected token in `ignore_tkr` directive",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
            throw SemanticAbort();
        }
    }

    void apply_ignore_tkr_to_dummy(const std::string &name,
            const PendingIgnoreTkr &item, bool from_bare_directive,
            ASR::abiType proc_abi) {
        ASR::symbol_t *sym = current_scope->get_symbol(name);
        if (sym == nullptr) {
            declare_undeclared_dummy_arg(name, item.loc, current_scope->counter, false);
            sym = current_scope->get_symbol(name);
        }
        if (sym == nullptr) {
            diag.add(diag::Diagnostic(
                "`" + name + "` in `ignore_tkr`/`no_arg_check` directive must be a dummy argument",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {item.loc})}));
            throw SemanticAbort();
        }
        sym = ASRUtils::symbol_get_past_external(sym);
        if (!ASR::is_a<ASR::Variable_t>(*sym)) {
            if (from_bare_directive) return;
            diag.add(diag::Diagnostic(
                "procedure dummy argument `" + name + "` cannot have `ignore_tkr`/`no_arg_check`",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {item.loc})}));
            throw SemanticAbort();
        }
        ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(sym);
        if (ASR::is_a<ASR::FunctionType_t>(*ASRUtils::type_get_past_allocatable_pointer(v->m_type))) {
            if (from_bare_directive) return;
            diag.add(diag::Diagnostic(
                "procedure dummy argument `" + name + "` cannot have `ignore_tkr`/`no_arg_check`",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {item.loc})}));
            throw SemanticAbort();
        }
        if (item.unsupported_p) {
            diag.add(diag::Diagnostic(
                "unsupported `ignore_tkr` letter `p` (allocatable/pointer relaxation is not supported)",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {item.loc})}));
            throw SemanticAbort();
        }
        bool u_type = item.type || (v->m_ignore_tkr && v->m_ignore_tkr->m_type);
        bool u_kind = item.kind || (v->m_ignore_tkr && v->m_ignore_tkr->m_kind);
        bool u_rank = item.rank || (v->m_ignore_tkr && v->m_ignore_tkr->m_rank);
        bool u_device = item.device || (v->m_ignore_tkr && v->m_ignore_tkr->m_device);
        bool u_contiguous = item.contiguous || (v->m_ignore_tkr && v->m_ignore_tkr->m_contiguous);
        if (v->m_value_attr) {
            diag.add(diag::Diagnostic(
                "dummy argument `" + name + "` with `ignore_tkr`/`no_arg_check` cannot have the value attribute",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {item.loc})}));
            throw SemanticAbort();
        }
        if ((u_type || u_kind || u_rank) &&
                (ASRUtils::is_allocatable(v->m_type) || ASRUtils::is_pointer(v->m_type) || v->n_codims > 0)) {
            diag.add(diag::Diagnostic(
                "dummy argument `" + name + "` with `ignore_tkr`/`no_arg_check` cannot be allocatable, pointer, or a coarray",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {item.loc})}));
            throw SemanticAbort();
        }
        if (u_rank && ASRUtils::is_descriptor_dummy_for_ignore_tkr(v)) {
            diag.add(diag::Diagnostic(
                "dummy argument `" + name + "` with `ignore_tkr`/`no_arg_check` cannot ignore rank on an assumed-shape or assumed-rank array",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {item.loc})}));
            throw SemanticAbort();
        }
        if ((u_type || u_kind || u_rank) && proc_abi == ASR::abiType::BindC) {
            ASR::ttype_t *vt = ASRUtils::type_get_past_allocatable_pointer(v->m_type);
            bool is_bindc_str_desc = false;
            if (ASR::is_a<ASR::Array_t>(*vt)) {
                ASR::Array_t *arr = ASR::down_cast<ASR::Array_t>(vt);
                is_bindc_str_desc =
                    (arr->m_physical_type == ASR::array_physical_typeType::PointerArray ||
                     arr->m_physical_type == ASR::array_physical_typeType::UnboundedPointerArray) &&
                    ASR::is_a<ASR::String_t>(*arr->m_type) &&
                    ASR::down_cast<ASR::String_t>(arr->m_type)->m_len_kind ==
                        ASR::string_length_kindType::AssumedLength;
            } else if (ASR::is_a<ASR::String_t>(*vt)) {
                is_bindc_str_desc = ASR::down_cast<ASR::String_t>(vt)->m_len_kind ==
                    ASR::string_length_kindType::AssumedLength;
            }
            if (is_bindc_str_desc) {
                diag.add(diag::Diagnostic(
                    "dummy argument `" + name + "` cannot ignore type, kind, or rank on a bind(C) assumed-length character descriptor dummy",
                    diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {item.loc})}));
                throw SemanticAbort();
            }
        }
        v->m_ignore_tkr = ASRUtils::make_ignore_tkr(
            al, item.loc, u_type, u_kind, u_rank, u_device, u_contiguous);
    }

    void process_ignore_tkr_directives(ASR::abiType proc_abi,
            const Vec<ASR::expr_t*> *explicit_proc_args = nullptr) {
        if (pending_ignore_tkr.empty()) return;
        std::vector<std::string> all_dummies;
        auto add_dummy = [&](const std::string &n) {
            if (n.empty() || n == "__lfortran_alt_ret") return;
            if (std::find(all_dummies.begin(), all_dummies.end(), n) == all_dummies.end()) {
                all_dummies.push_back(n);
            }
        };
        if (explicit_proc_args != nullptr) {
            for (size_t i = 0; i < explicit_proc_args->size(); i++) {
                ASR::expr_t *a = explicit_proc_args->p[i];
                if (a && ASR::is_a<ASR::Var_t>(*a)) {
                    add_dummy(to_lower(ASRUtils::symbol_name(ASR::down_cast<ASR::Var_t>(a)->m_v)));
                }
            }
        }
        for (const auto &n : current_procedure_args) add_dummy(n);
        for (const auto &n : current_entry_args) add_dummy(n);

        for (const auto &item : pending_ignore_tkr) {
            try {
                if (item.name.empty()) {
                    for (const auto &d : all_dummies) {
                        apply_ignore_tkr_to_dummy(d, item, true, proc_abi);
                    }
                } else {
                    if (std::find(all_dummies.begin(), all_dummies.end(), item.name) == all_dummies.end()) {
                        diag.add(diag::Diagnostic(
                            "`" + item.name + "` in `ignore_tkr`/`no_arg_check` directive must be a dummy argument",
                            diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {item.loc})}));
                        throw SemanticAbort();
                    }
                    apply_ignore_tkr_to_dummy(item.name, item, false, proc_abi);
                }
            } catch (SemanticAbort &e) {
                if (!compiler_options.continue_compilation) throw e;
            }
        }
        pending_ignore_tkr.clear();
    }

    void clear_non_dummy_ignore_tkr(SymbolTable *scope) {
        if (!scope) return;
        for (auto &item : scope->get_scope()) {
            if (ASR::is_a<ASR::Variable_t>(*item.second)) {
                ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(item.second);
                if (v->m_ignore_tkr != nullptr && !ASRUtils::is_arg_dummy(v->m_intent)) {
                    v->m_ignore_tkr = nullptr;
                }
            }
        }
    }
    std::map<std::string, std::vector<AST::arg_t>> entry_function_args;
    std::set<std::string> loaded_submodules;
    std::string dt_name;
    struct TypeInitializer {
        SymbolTable *scope, *type_scope;
        std::string type_name, procedure_name;
        Location loc;
    };
    std::vector<TypeInitializer> pending_type_initializers;
    // Implements statements whose initializers overload the constructor of
    // a type of their unit. A statement can precede the type, so they are
    // registered once the declarations of the unit are complete.
    struct ImplementsInitializers {
        SymbolTable *scope;
        std::string type_name;
        const AST::Implements_t *implements;
    };
    std::vector<ImplementsInitializers> pending_implements_initializers;
    // The types of a unit that an implements statement of the unit names,
    // by unit scope and type name.
    std::set<std::pair<SymbolTable*, std::string>> implements_statement_types;
    // A procedure an implements statement binds to an initializer
    // (TypeSetConversion) or operator requirement.
    struct DeclaredTraitOperation {
        ASR::type_set_operation_t *operation;
        ASR::symbol_t *procedure;
        Location loc;
        bool used;
    };
    std::map<SymbolTable*, std::map<std::string, ASR::accessType>> initializer_access;
    bool is_interface = false;
    int program_count = 0; // To track number of program units in a single file
    Location first_program_loc; // Location of the first program unit
    std::string interface_name = "";
    ASR::symbol_t *current_module_sym = nullptr;

    ASR::ttype_t *tmp_type;

    // Sets `current_entry_args` to the dummy arguments of the ENTRY
    // statements among `items`, the items of the program unit being
    // visited, and restores the enclosing unit's on the way out.
    struct EntryArgsScope {
        SymbolTableVisitor &v;
        std::vector<std::string> enclosing;

        EntryArgsScope(SymbolTableVisitor &v_, AST::decl_stmt_t **items,
                size_t n_items) : v(v_) {
            enclosing.swap(v.current_entry_args);
            for (size_t i = 0; i < n_items; i++) {
                if (!AST::is_a<AST::Entry_t>(*items[i])) continue;
                AST::Entry_t *entry = AST::down_cast<AST::Entry_t>(items[i]);
                for (size_t j = 0; j < entry->n_args; j++) {
                    if (entry->m_args[j].m_arg) {
                        v.current_entry_args.push_back(
                            to_lower(entry->m_args[j].m_arg));
                    }
                }
            }
        }

        ~EntryArgsScope() {
            v.current_entry_args.swap(enclosing);
        }
    };

    struct ContainedProcedureScope;
    ContainedProcedureScope *contained_procedure_scope = nullptr;

    // Record lexical procedure declarations without visiting their specification
    // parts before their host's declarations are complete.
    struct ContainedProcedureScope {
        SymbolTableVisitor &v;
        ContainedProcedureScope *enclosing;
        SymbolTable *scope;
        AST::program_unit_t **procedures;
        size_t n_procedures;
        // Whether these are the module procedures of a module or submodule,
        // and then its specification part.
        bool is_module;
        // Whether these are the procedures of a template.
        bool is_template = false;
        AST::decl_stmt_t **module_items;
        size_t n_module_items;

        ContainedProcedureScope(SymbolTableVisitor &v_,
                AST::program_unit_t **procedures_, size_t n_procedures_,
                bool is_module_=false, AST::decl_stmt_t **module_items_=nullptr,
                size_t n_module_items_=0)
            : v(v_), enclosing(v_.contained_procedure_scope),
              scope(v_.current_scope), procedures(procedures_),
              n_procedures(n_procedures_), is_module(is_module_),
              module_items(module_items_), n_module_items(n_module_items_) {
            v.contained_procedure_scope = this;
        }

        ~ContainedProcedureScope() {
            v.contained_procedure_scope = enclosing;
        }

        AST::program_unit_t *find(const std::string &name) {
            for (size_t i = 0; i < n_procedures; i++) {
                AST::program_unit_t *p = procedures[i];
                if (AST::is_a<AST::TraitProcedure_t>(*p)) {
                    AST::program_unit_t *inner =
                        AST::down_cast<AST::TraitProcedure_t>(p)->m_procedure;
                    const char *inner_name = AST::is_a<AST::Function_t>(*inner)
                        ? AST::down_cast<AST::Function_t>(inner)->m_name
                        : AST::down_cast<AST::Subroutine_t>(inner)->m_name;
                    if (to_lower(inner_name) == name) return p;
                }
                if (AST::is_a<AST::Function_t>(*p)) {
                    if (to_lower(AST::down_cast<AST::Function_t>(p)->m_name) == name) {
                        return p;
                    }
                } else if (AST::is_a<AST::Subroutine_t>(*p)) {
                    if (to_lower(AST::down_cast<AST::Subroutine_t>(p)->m_name) == name) {
                        return p;
                    }
                }
            }
            return nullptr;
        }

        // Whether these are internal procedures, those that a main program
        // or a procedure contains. The procedures of a module, a submodule
        // or a template are not.
        bool are_internal() const {
            return !is_module && !is_template;
        }

        // Whether an interface body of the module's specification part
        // declares the procedure `name`.
        bool has_interface_body(const std::string &name) {
            return interface_body_declares(module_items, 0, n_module_items, name);
        }

    };

    // Whether an interface body in `items[start:n_items]`, a part of a
    // specification part, declares the procedure `name`.
    static bool interface_body_declares(AST::decl_stmt_t **items, size_t start,
            size_t n_items, const std::string &name) {
        for (size_t i = start; i < n_items; i++) {
            if (!AST::is_a<AST::Interface_t>(*items[i])) continue;
            AST::Interface_t *interface = AST::down_cast<AST::Interface_t>(items[i]);
            for (size_t j = 0; j < interface->n_items; j++) {
                if (!AST::is_a<AST::InterfaceProc_t>(*interface->m_items[j])) {
                    continue;
                }
                AST::program_unit_t *p = AST::down_cast<AST::InterfaceProc_t>(
                    interface->m_items[j])->m_proc;
                if ((AST::is_a<AST::Function_t>(*p)
                        && to_lower(AST::down_cast<AST::Function_t>(p)->m_name) == name)
                        || (AST::is_a<AST::Subroutine_t>(*p)
                        && to_lower(AST::down_cast<AST::Subroutine_t>(p)->m_name) == name)) {
                    return true;
                }
            }
        }
        return false;
    }

    // Whether `items[i]`, a statement of the specification part `items` of
    // a function or subroutine, is a procedure declaration statement whose
    // interface is declared after it: by an interface body later in the
    // specification part or, if `contained` is given, by one of the internal
    // procedures `contained`. Such a statement is visited only once its
    // interface is defined.
    static bool has_interface_declared_later(AST::decl_stmt_t **items,
            size_t i, size_t n_items, ContainedProcedureScope *contained) {
        if (!AST::is_a<AST::Declaration_t>(*items[i])) return false;
        AST::Declaration_t *decl = AST::down_cast<AST::Declaration_t>(items[i]);
        if (!decl->m_vartype || !AST::is_a<AST::AttrType_t>(*decl->m_vartype)) {
            return false;
        }
        AST::AttrType_t *type = AST::down_cast<AST::AttrType_t>(decl->m_vartype);
        if (type->m_type != AST::decl_typeType::TypeProcedure || !type->m_name) {
            return false;
        }
        std::string name = to_lower(type->m_name);
        return interface_body_declares(items, i + 1, n_items, name)
            || (contained && contained->find(name));
    }

    void visit_later_interface_decls(const Vec<AST::decl_stmt_t*> &decls) {
        for (AST::decl_stmt_t *decl : decls) {
            is_Function = true;
            try {
                visit_decl_stmt(*decl);
            } catch (SemanticAbort &e) {
                is_Function = false;
                if ( !compiler_options.continue_compilation ) throw e;
            }
            is_Function = false;
        }
    }

    // A module procedure, or a procedure of an interface body in the
    // module's specification part, is not defined until its turn comes, so
    // until then its name must not be taken to be an intrinsic procedure.
    // Neither is an internal procedure that its host defines later, except
    // in an interface body, which does not access its host. Every other
    // name that the scoping units being visited do not declare can be. A
    // name declared only by the placeholder of a procedure interface, see
    // `pending_proc_placeholders`, is not declared yet either.
    bool is_in_interface_body() const {
        return is_interface;
    }

    ProcedureDeclaredLater procedure_declared_later(const std::string &name) {
        for (ContainedProcedureScope *procedures = contained_procedure_scope;
                procedures; procedures = procedures->enclosing) {
            ASR::symbol_t *declared = procedures->scope->get_symbol(name);
            if (declared && !is_pending_proc_placeholder(declared)) continue;
            if (procedures->is_module) {
                if (procedures->find(name) || procedures->has_interface_body(name)) {
                    return ProcedureDeclaredLater::InModule;
                }
            } else if (!is_interface && procedures->find(name)) {
                return ProcedureDeclaredLater::InHost;
            }
        }
        return ProcedureDeclaredLater::No;
    }

    bool host_being_visited(SymbolTable *scope, const std::string &name,
            bool &contains_internal) {
        for (ContainedProcedureScope *procedures = contained_procedure_scope;
                procedures; procedures = procedures->enclosing) {
            if (procedures->scope == scope) {
                contains_internal = procedures->are_internal()
                    && procedures->find(name);
                return true;
            }
        }
        return false;
    }

    struct PendingInstantiationRestriction {
        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs;
        ASR::Function_t *restriction;
        ASR::symbol_t *actual;
        Location loc;
        uint32_t instantiation;
    };
    std::map<ASR::symbol_t*, const AST::program_unit_t*> forward_instantiation_procedures;
    std::vector<PendingInstantiationRestriction> pending_instantiation_restrictions;

    ASR::symbol_t *resolve_instantiation_procedure(const std::string &name,
            ASR::Function_t *restriction,
            const std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &type_subs,
            const std::map<std::string, ASR::symbol_t*> &symbol_subs,
            const Location &loc) {
        for (SymbolTable *scope = current_scope; scope; scope = scope->parent) {
            if (ASR::symbol_t *sym = scope->get_symbol(name)) return sym;
            for (ContainedProcedureScope *procedures = contained_procedure_scope;
                    procedures; procedures = procedures->enclosing) {
                if (procedures->scope != scope) continue;
                AST::program_unit_t *declaration = procedures->find(name);
                if (!declaration) continue;
                if (AST::is_a<AST::TraitProcedure_t>(*declaration)
                        || (AST::is_a<AST::Function_t>(*declaration)
                        && AST::down_cast<AST::Function_t>(declaration)->n_temp_args > 0)
                        || (AST::is_a<AST::Subroutine_t>(*declaration)
                        && AST::down_cast<AST::Subroutine_t>(declaration)->n_temp_args > 0)) {
                    diag.add(diag::Diagnostic(
                        "templated procedure '" + name
                            + "' cannot be used as a procedure argument",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {loc})}));
                    throw SemanticAbort();
                }
                // This is a provisional interface, not a declaration of the
                // actual's locals. Keep its identity for substitutions and
                // check the real interface once CONTAINS has defined it.
                auto substitutions = symbol_subs;
                ASR::symbol_t *sym = instantiate_symbol(al, scope, type_subs,
                    substitutions, name, &restriction->base, diag);
                forward_instantiation_procedures[sym] = declaration;
                return sym;
            }
        }
        return nullptr;
    }

    bool is_forward_instantiation_procedure(ASR::symbol_t *sym) {
        return forward_instantiation_procedures.count(sym) != 0;
    }

    ASR::asr_t *complete_instantiation_procedure(ASR::asr_t *definition,
            SymbolTable *scope, const AST::program_unit_t &declaration) {
        for (auto it = forward_instantiation_procedures.begin();
                it != forward_instantiation_procedures.end(); ++it) {
            ASR::symbol_t *sym = it->first;
            if (it->second != &declaration
                    || ASRUtils::symbol_parent_symtab(sym) != scope) continue;
            // A same-name generic can change the definition's symbol-table key,
            // but substitutions must keep the original symbol and type identity.
            scope->erase_symbol(ASRUtils::symbol_name(sym));
            ASR::Function_t *forward = ASR::down_cast<ASR::Function_t>(sym);
            ASR::Function_t *actual = ASR::down_cast2<ASR::Function_t>(definition);
            ASR::FunctionType_t *signature = ASRUtils::get_FunctionType(forward);
            *signature = *ASRUtils::get_FunctionType(actual);
            *forward = *actual;
            forward->m_function_signature = &signature->base;
            forward->m_symtab->asr_owner = &forward->base.base;
            forward_instantiation_procedures.erase(it);
            return &forward->base.base;
        }
        return definition;
    }

    void check_pending_instantiation_restrictions() {
        LCOMPILERS_ASSERT(forward_instantiation_procedures.empty() || diag.has_error());
        std::set<uint32_t> failed_instantiations;
        for (auto &pending : pending_instantiation_restrictions) {
            // An earlier error may already have rejected the instantiation.
            if (instantiate_symbols.count(pending.instantiation) == 0) continue;
            // A failed procedure declaration has already issued its diagnostic.
            if (is_forward_instantiation_procedure(pending.actual)) {
                failed_instantiations.insert(pending.instantiation);
                continue;
            }
            std::map<std::string, ASR::symbol_t*> substitutions;
            try {
                check_restriction(pending.type_subs, substitutions,
                    pending.restriction, pending.actual, pending.loc, diag,
                    []() { throw SemanticAbort(); });
            } catch (SemanticAbort &) {
                if (!compiler_options.continue_compilation) throw;
                failed_instantiations.insert(pending.instantiation);
            }
        }
        for (uint32_t instantiation : failed_instantiations) {
            // Later declarations can already reference the instantiated types
            // and interfaces. Keep those anchors, but never build rejected bodies.
            instantiate_types.erase(instantiation);
            instantiate_symbols.erase(instantiation);
        }
    }

    static bool is_equivalence_declaration(AST::decl_stmt_t* decl) {
        if (AST::is_a<AST::Declaration_t>(*decl)) {
            AST::Declaration_t* d = AST::down_cast<AST::Declaration_t>(decl);
            for (size_t i = 0; i < d->n_attributes; i++) {
                if (AST::is_a<AST::AttrEquivalence_t>(*d->m_attributes[i])) {
                    return true;
                }
            }
        }
        return false;
    }

    static bool is_common_declaration(AST::decl_stmt_t* decl) {
        if (AST::is_a<AST::Declaration_t>(*decl)) {
            AST::Declaration_t* d = AST::down_cast<AST::Declaration_t>(decl);
            for (size_t i = 0; i < d->n_attributes; i++) {
                if (AST::is_a<AST::AttrCommon_t>(*d->m_attributes[i])) {
                    return true;
                }
            }
        }
        return false;
    }

    SymbolTableVisitor(Allocator &al, SymbolTable *symbol_table,
        diag::Diagnostics &diagnostics, CompilerOptions &compiler_options,
        std::map<uint64_t, std::map<std::string, ASR::ttype_t*>> &implicit_mapping,
        std::map<uint64_t, std::vector<std::string>>& external_procedures_mapping,
        std::map<uint32_t, std::set<std::string>> &procedure_references,
        std::map<uint64_t, std::vector<std::string>>& explicit_intrinsic_procedures_mapping,
        std::map<uint32_t, std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>>> &instantiate_types,
        std::map<uint32_t, std::map<std::string, ASR::symbol_t*>> &instantiate_symbols,
        std::map<std::string, std::map<std::string, std::vector<AST::decl_stmt_t*>>> &entry_functions,
        std::map<std::string, std::vector<int>> &entry_function_arguments_mapping,
        std::map<uint32_t, std::vector<ASR::stmt_t*>> &data_structure,
        GenericInstanceCompletions &generic_instance_completions,
        std::set<ASR::symbol_t*> &getter_functions, LCompilers::LocationManager &lm)
      : CommonVisitor(
            al, symbol_table, diagnostics, compiler_options, implicit_mapping,
            external_procedures_mapping, procedure_references,
            explicit_intrinsic_procedures_mapping,
            instantiate_types, instantiate_symbols, entry_functions,
            entry_function_arguments_mapping, data_structure,
            generic_instance_completions, getter_functions, lm
        ) {}

    void visit_TranslationUnit(const AST::TranslationUnit_t &x) {
        if (!current_scope) {
            current_scope = al.make_new<SymbolTable>(nullptr);
        }
        LCOMPILERS_ASSERT(current_scope != nullptr);
        global_scope = current_scope;
        // Reset program counter for this translation unit 
        program_count = 0;
        // Create the TU early, so that asr_owner is set, so that
        // ASRUtils::get_tu_symtab() can be used, which has an assert
        // for asr_owner.
        ASR::asr_t *tmp0 = ASR::make_TranslationUnit_t(al, x.base.base.loc,
            current_scope, nullptr, 0, nullptr);
        if (compiler_options.interactive) {
            auto &types = implicit_mapping[get_hash(tmp0)];
            types = implicit_dictionary;
            if (types.empty()) {
                Location loc = x.base.base.loc;
                populate_implicit_dictionary(loc, types);
            }
        }

        tu_block_data_names.clear();
        for (size_t i=0; i<x.n_items; i++) {
            if (x.m_items[i]->type == AST::astType::mod) {
                AST::mod_t *mod = AST::down_cast<AST::mod_t>(x.m_items[i]);
                if (AST::is_a<AST::BlockData_t>(*mod)) {
                    AST::BlockData_t *bd = AST::down_cast<AST::BlockData_t>(mod);
                    if (bd->m_name) {
                        tu_block_data_names.insert(to_lower(bd->m_name));
                    }
                }
            }
        }

        // The declarations of the global scope of interactive evaluation. As
        // in a scoping unit, its EQUIVALENCE statements are visited after
        // its views of common blocks are complete.
        std::vector<AST::decl_stmt_t*> global_declarations;
        std::vector<AST::decl_stmt_t*> global_equivalences;
        for (size_t i=0; i<x.n_items; i++) {
            AST::astType t = x.m_items[i]->type;
            // Executable statements and expressions of the global scope are
            // handled by the body visitor, everything else declares symbols
            if (t == AST::astType::expr) continue;
            if (t == AST::astType::decl_stmt && AST::is_executable_stmt(
                    *AST::down_cast<AST::decl_stmt_t>(x.m_items[i]))) continue;
            if (t == AST::astType::decl_stmt) {
                AST::decl_stmt_t *d = AST::down_cast<AST::decl_stmt_t>(x.m_items[i]);
                global_declarations.push_back(d);
                if (is_equivalence_declaration(d)) {
                    global_equivalences.push_back(d);
                    continue;
                }
            }
            try {
                // A program unit has no host, so it never starts from the
                // implicit typing rules of an earlier one (F2018 8.7 p4),
                // even if an aborted unit left its rules on the stack.
                implicit_stack.clear();
                if (compiler_options.interactive) {
                    implicit_dictionary = implicit_mapping[get_hash(tmp0)];
                }
                visit_ast(*x.m_items[i]);
                if (t == AST::astType::program_unit) {
                    // An external procedure has no host to build its generic
                    // interfaces, or to define the procedures its procedure
                    // placeholders stand for.
                    add_generic_procedures();
                    evaluate_postponed_calls_to_genericProcedure();
                    resolve_proc_pointer_placeholders();
                    report_unresolved_proc_placeholders();
                }
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
                // Drop what the aborted program unit left pending.
                generic_procedures.clear();
                postponed_genericProcedure_calls_vec.clear();
                // An aborted program unit can leave its scope current.
                current_scope = global_scope;
                pending_proc_placeholders.clear();
                deferred_procedure_component_values.clear();
            }
        }
        if (!global_declarations.empty()) {
            complete_common_blocks(global_declarations.data(),
                global_declarations.size());
            for (AST::decl_stmt_t *d : global_equivalences) {
                try {
                    visit_decl_stmt(*d);
                } catch (SemanticAbort &e) {
                    if ( !compiler_options.continue_compilation ) throw e;
                }
            }
            resolve_omp_threadprivate_vars(global_declarations.data(),
                global_declarations.size());
        }
        // The operator interfaces of external procedures that are not
        // followed by a module or a main program.
        add_overloaded_procedures();
        check_pending_instantiation_restrictions();
        report_saved_without_declaration();
        validate_pending_contiguous();
        tu_block_data_names.clear();
        report_untyped_attribute_symbols();
        global_scope = nullptr;
        tmp = tmp0;
        if (pre_declared_array_dims.size() > 0) {
            std::string sym_name = "";
            for (auto &it: pre_declared_array_dims) {
                if (it.second == 2) continue;
                if (sym_name.empty()) {
                     sym_name += it.first;
                } else {
                     sym_name += ", " + it.first;
                }
            }
            if (!sym_name.empty()) {
                diag.add(diag::Diagnostic(
                    sym_name + " is/are used as dimensions but not declared",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.base.base.loc})}));
                throw SemanticAbort();
            }
        }
    }

    void visit_ImplicitNone(const AST::ImplicitNone_t &x) {
        for (size_t i = 0; i < x.n_specs; i++) {
            if (AST::is_a<AST::ImplicitNoneExternal_t>(*x.m_specs[i])) {
                diag.semantic_error_label(
                    "implicit none(external) is not supported in interactive cells",
                    {x.base.base.loc}, "unsupported implicit none specifier");
                throw SemanticAbort();
            }
        }
        auto &types = implicit_mapping[get_hash(current_scope->asr_owner)];
        for (char ch = 'a'; ch <= 'z'; ch++) {
            types[std::string(1, ch)] = nullptr;
        }
        implicit_dictionary = types;
        tmp = nullptr;
    }

    // A `private` statement in the type-bound procedure part of a derived
    // type makes its bindings private unless they are declared `public`.
    void visit_Private(const AST::Private_t&) {
        binding_dflt_access = ASR::accessType::Private;
    }

    void visit_FinalName(const AST::FinalName_t& x) {
        final_proc_names.push_back(al, s2c(al, to_lower(x.m_name)));
    }

    void initialize_has_submodules(ASR::Module_t* m) {
        if (m->m_parent_module) {
            return ;
        }

        bool is_parent_module = false;
        for(auto &item : m->m_symtab->get_scope()){
            if (ASR::is_a<ASR::Function_t>(*item.second)) {
                ASR::Function_t* func = ASR::down_cast<ASR::Function_t>(item.second);
                ASR::FunctionType_t* func_type = ASR::down_cast<ASR::FunctionType_t>(func->m_function_signature);
                if (func_type->m_module) {
                    is_parent_module = true;
                    break;
                }
            }
        }

        m->m_has_submodules = is_parent_module;
    }

    void populate_implicit_dictionary(Location &a_loc, std::map<std::string, ASR::ttype_t*> &implicit_dictionary) {
        for (char ch='i'; ch<='n'; ch++) {
            implicit_dictionary[std::string(1, ch)] = ASRUtils::TYPE(ASR::make_Integer_t(al, a_loc, compiler_options.po.default_integer_kind));
        }

        for (char ch='o'; ch<='z'; ch++) {
            implicit_dictionary[std::string(1, ch)] = ASRUtils::TYPE(ASR::make_Real_t(
                al, a_loc, compiler_options.po.default_real_kind));
        }

        for (char ch='a'; ch<='h'; ch++) {
            implicit_dictionary[std::string(1, ch)] = ASRUtils::TYPE(ASR::make_Real_t(
                al, a_loc, compiler_options.po.default_real_kind));
        }
    }

    // A scoping unit has at most one IMPLICIT NONE statement (F2018 8.7),
    // whether or not implicit typing is enabled. Every later one is reported.
    template <typename T>
    void check_single_implicit_none(const T &x) {
        bool seen_implicit_none = false;
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_a<AST::ImplicitNone_t>(*x.m_items[i])) continue;
            if (seen_implicit_none) {
                diag.add(diag::Diagnostic(
                    "duplicate implicit none statement",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.m_items[i]->base.loc})}));
                if (!compiler_options.continue_compilation) {
                    throw SemanticAbort();
                }
            }
            seen_implicit_none = true;
        }
    }

    template <typename T>
    void process_implicit_statements(const T &x, std::map<std::string, ASR::ttype_t*> &implicit_dictionary) {
        size_t n_implicit = AST::count_kind(x.m_items, x.n_items,
            AST::DeclStmtKind::Implicit);
        size_t n_implicit_none = 0;
        for (size_t i=0; i<x.n_items; i++) {
            if (AST::is_a<AST::ImplicitNone_t>(*x.m_items[i])) n_implicit_none++;
        }
        if (implicit_stack.size() > 0 && !is_interface) {
            // A procedure contained in a module, submodule, program or
            // procedure starts from its host's mapping; its own IMPLICIT
            // statements, if any, override only the letters they name
            // (F2018 8.7 p4). Interface bodies start from the default rules.
            implicit_dictionary = implicit_stack.back();
            if (n_implicit == 0) return;
        }
        //iterate over all implicit statements
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Implicit)) continue;
            //check if the implicit statement is of type "none"
            if (AST::is_a<AST::ImplicitNone_t>(*x.m_items[i])) {
                // `implicit none (external)` alone keeps the implicit typing
                // rules; only `implicit none` and `implicit none (type)` clear
                // them and exclude other IMPLICIT statements (F2018 C894).
                AST::ImplicitNone_t *none = AST::down_cast<AST::ImplicitNone_t>(x.m_items[i]);
                bool none_type = none->n_specs == 0;
                for (size_t si = 0; si < none->n_specs; si++) {
                    if (AST::is_a<AST::ImplicitNoneType_t>(*none->m_specs[si])) {
                        none_type = true;
                    }
                }
                if (!none_type) continue;
                //if yes, clear the implicit dictionary i.e. set all characters to nullptr
                if (n_implicit != n_implicit_none) {
                    diag.add(diag::Diagnostic(
                        "No other implicit statement is allowed when 'implicit none' is used",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.m_items[i]->base.loc})}));
                    throw SemanticAbort();
                }
                for (auto &it: implicit_dictionary) {
                    it.second = nullptr;
                }
            } else {
                //if no, then it is of type "implicit"
                //get the implicit statement
                AST::Implicit_t* implicit = AST::down_cast<AST::Implicit_t>(x.m_items[i]);
                for (size_t si=0;si<implicit->n_specs;++si) {
                    AST::ImplicitSpec_t* spec = AST::down_cast<AST::ImplicitSpec_t>(implicit->m_specs[si]);
                    AST::AttrType_t *attr_type = AST::down_cast<AST::AttrType_t>(spec->m_type);
                    AST::decl_typeType ast_type=attr_type->m_type;
                    ASR::ttype_t *type = nullptr;
                    //convert the ast_type to asr_type
                    int i_kind = compiler_options.po.default_integer_kind;
                    int a_kind = 4;
                    if (ast_type == AST::decl_typeType::TypeLogical) {
                        a_kind = compiler_options.po.default_integer_kind;
                    } else if (ast_type == AST::decl_typeType::TypeReal
                            || ast_type == AST::decl_typeType::TypeComplex) {
                        a_kind = compiler_options.po.default_real_kind;
                    }
                    int a_len = -10;
                    if (attr_type->m_kind != nullptr) {
                       if (attr_type->n_kind == 1) {
                          visit_expr(*attr_type->m_kind->m_value);
                          ASR::expr_t* kind_expr = ASRUtils::EXPR(tmp);
                          if (attr_type->m_type == AST::decl_typeType::TypeCharacter) {
                             a_len = ASRUtils::extract_len<SemanticAbort>(kind_expr, x.base.base.loc, diag);
                          } else {
                             a_kind = ASRUtils::extract_kind<SemanticAbort>(kind_expr, x.base.base.loc, diag);
                             i_kind = a_kind;
                          }
                       } else {
                         diag.add(diag::Diagnostic(
                             "Only one kind item supported for now",
                             diag::Level::Error, diag::Stage::Semantic, {
                                 diag::Label("", {x.base.base.loc})}));
                         throw SemanticAbort();
                       }
                    }
                    switch (ast_type) {
                        case (AST::decl_typeType::TypeInteger) : {
                            type = ASRUtils::TYPE(ASR::make_Integer_t(al, x.base.base.loc, i_kind));
                            break;
                        }
                        case (AST::decl_typeType::TypeReal) : {
                            type = ASRUtils::TYPE(ASR::make_Real_t(al, x.base.base.loc, a_kind));
                            break;
                        }
                        case (AST::decl_typeType::TypeDoublePrecision) : {
                            type = ASRUtils::TYPE(ASR::make_Real_t(al, x.base.base.loc,
                                compiler_options.po.default_double_kind));
                            break;
                        }
                        case (AST::decl_typeType::TypeComplex) : {
                            type = ASRUtils::TYPE(ASR::make_Complex_t(al, x.base.base.loc, a_kind));
                            break;
                        }
                        case (AST::decl_typeType::TypeLogical) : {
                            type = ASRUtils::TYPE(ASR::make_Logical_t(al, x.base.base.loc, a_kind));
                            break;
                        }
                        case (AST::decl_typeType::TypeCharacter) : {
                            type = ASRUtils::TYPE(ASR::make_String_t(al, x.base.base.loc, 1, 
                                ASRUtils::EXPR(ASR::make_IntegerConstant_t(
                                    al, x.base.base.loc, a_len,
                                    ASRUtils::TYPE(ASR::make_Integer_t(al, x.base.base.loc, 4)))),
                                    ASR::string_length_kindType::ExpressionLength,
                                ASR::string_physical_typeType::DescriptorString));
                            break;
                        }
                        default :
                            diag.add(diag::Diagnostic(
                                              "Return type not supported",
                                              diag::Level::Error, diag::Stage::Semantic, {
                                                diag::Label("", {x.base.base.loc})}));
                            throw SemanticAbort();
                    }
                  //iterate over all implicit rules
                  for (size_t j=0;j<spec->n_specs;j++) {
                    //cast x.m_specs[j] to AST::LetterSpec_t
                    AST::LetterSpec_t* letter_spec = AST::down_cast<AST::LetterSpec_t>(spec->m_specs[j]);
                    char *start=letter_spec->m_start;
                    char *end=letter_spec->m_end;
                    if (!start) {
                        implicit_dictionary[to_lower(std::string(1, *end))] = type;
                    } else {
                        for(char ch=*start; ch<=*end; ch++){
                            implicit_dictionary[to_lower(std::string(1, ch))] = type;
                      }
                    }
                  }
                }
            }
        }
    }


    void print_implicit_dictionary(std::map<std::string, ASR::ttype_t*> &implicit_dictionary) {
        std::cout << "Implicit Dictionary: " << std::endl;
        for (auto it: implicit_dictionary) {
            if (it.second) {
                std::cout << it.first << " " << ASRUtils::type_to_str_fortran_expr(it.second, nullptr) << std::endl;
            } else {
                std::cout << it.first << " " << "NULL" << std::endl;
            }
        }
    }

    template <typename T, typename R>
    void visit_ModuleSubmoduleCommon(const T &x, std::string parent_name="",
            std::string qualified_name="") {
        DeclaredUnitName declared_unit_name(declared_unit_names, x.m_name);
        ScopingUnitScope scoping_unit_scope(*this,
            x.class_type == AST::modType::Submodule
                ? ScopingUnitKind::Submodule : ScopingUnitKind::Module);
        PendingAttributeScope pending_attribute_scope(*this, x.m_items, x.n_items);
        ImplicitNoneScope implicit_none_scope(*this, x.m_items, x.n_items);
        assgn_proc_names_locations.clear();
        class_procedures.clear();
        later_module_procedure_bindings.clear();
        later_generic_class_procedures.clear();
        // Access assigned by name in an earlier module of the same file must
        // not carry over to a same-named entity of this module.
        assgnd_access.clear();
        access_spec_locs.clear();
        size_t n_errors_before = count_errors();
        SymbolTable *parent_scope = current_scope;
        current_scope = al.make_new<SymbolTable>(parent_scope);
        access_spec_scope = current_scope;
        struct SubmoduleHostScopeGuard {
            SymbolTable *&scope;
            std::set<std::string> &syms;
            ~SubmoduleHostScopeGuard() {
                scope = nullptr;
                syms.clear();
            }
        } submodule_host_scope_guard{current_submodule_scope, submodule_host_symbols};
        ContainedProcedureScope contained_procedures(*this, x.m_contains, x.n_contains,
            true, x.m_items, x.n_items);
        // Isolate this module's externals from a previous program unit, and
        // restore that unit's list when the module ends so a later sibling
        // does not inherit them.
        std::vector<std::string> saved_external_procedures = external_procedures;
        external_procedures.clear();
        module_instantiated_symbols.clear();
        current_module_dependencies.reserve(al, 4);
        generic_procedures.clear();
        ASR::asr_t *tmp0 = nullptr;
        // With separate compilation the module's own object defines its
        // procedures, and their deferring twins only if gpu_launch_sync runs
        // here (a device is selected). In the default mode the unit with the
        // main program defines them, and their twins if it is compiled with a
        // device, as a unit that calls them with one assumes.
        bool host_only_object = compiler_options.separate_compilation
            && gpu_device_selected(compiler_options.po) == GpuDevice::None;
        std::string sym_name = qualified_name.empty() ? to_lower(x.m_name) : qualified_name;
        if( x.class_type == AST::modType::Submodule ) {
            ASR::symbol_t* submod_parent = (ASR::symbol_t*)(ASRUtils::load_module(al, global_scope,
                                                parent_name, x.base.base.loc, false, loaded_submodules,
                                                compiler_options.po, !diag.has_error(),
                                                [&](const std::string &msg, const Location &loc) {
                                                    diag.add(diag::Diagnostic(
                                                        msg, diag::Level::Error, diag::Stage::Semantic, {
                                                            diag::Label("", {loc})}));
                                                    throw SemanticAbort();}, lm, compiler_options.separate_compilation
                                                ));
            ASR::Module_t *m = ASR::down_cast<ASR::Module_t>(submod_parent);
            tmp0 = ASR::make_Module_t(al, x.base.base.loc,
                                                /* a_symtab */ current_scope,
                                                /* a_name */ s2c(al, sym_name),
                                                m->m_name,
                                                nullptr,
                                                0,
                                                false, false, false,
                                                host_only_object, nullptr);
            std::set<std::string> submodule_proc_names;
            for (size_t i = 0; i < x.n_contains; i++) {
                AST::program_unit_t *pu = x.m_contains[i];
                if (AST::is_a<AST::Procedure_t>(*pu)) {
                    AST::Procedure_t *proc = AST::down_cast<AST::Procedure_t>(pu);
                    submodule_proc_names.insert(to_lower(proc->m_name));
                } else if (AST::is_a<AST::Function_t>(*pu)) {
                    AST::Function_t *fn = AST::down_cast<AST::Function_t>(pu);
                    for (size_t j = 0; j < fn->n_attributes; j++) {
                        if (AST::is_a<AST::SimpleAttribute_t>(*fn->m_attributes[j])) {
                            AST::SimpleAttribute_t *attr = AST::down_cast<AST::SimpleAttribute_t>(fn->m_attributes[j]);
                            if (attr->m_attr == AST::simple_attributeType::AttrModule) {
                                submodule_proc_names.insert(to_lower(fn->m_name));
                                break;
                            }
                        }
                    }
                } else if (AST::is_a<AST::Subroutine_t>(*pu)) {
                    AST::Subroutine_t *sub = AST::down_cast<AST::Subroutine_t>(pu);
                    for (size_t j = 0; j < sub->n_attributes; j++) {
                        if (AST::is_a<AST::SimpleAttribute_t>(*sub->m_attributes[j])) {
                            AST::SimpleAttribute_t *attr = AST::down_cast<AST::SimpleAttribute_t>(sub->m_attributes[j]);
                            if (attr->m_attr == AST::simple_attributeType::AttrModule) {
                                submodule_proc_names.insert(to_lower(sub->m_name));
                                break;
                            }
                        }
                    }
                }
            }
            std::string unsupported_sym_name = import_all(m, true, {},
                submodule_proc_names);
            if( !unsupported_sym_name.empty() ) {
                throw LCompilersException("'" + unsupported_sym_name + "' is not supported yet for declaring with use.");
            }
            current_submodule_scope = current_scope;
            submodule_host_symbols.clear();
            for (const auto &item : current_scope->get_scope()) {
                submodule_host_symbols.insert(item.first);
            }
            current_module_dependencies.push_back(al, s2c(al, parent_name));
            for (size_t i = 0; i < m->n_dependencies; i++) {
                current_module_dependencies.push_back(al, m->m_dependencies[i]);
            }
        } else {
            tmp0 = ASR::make_Module_t(al, x.base.base.loc,
                                                /* a_symtab */ current_scope,
                                                /* a_name */ s2c(al, to_lower(x.m_name)),
                                                nullptr,
                                                nullptr,
                                                0,
                                                false, false, false,
                                                host_only_object, nullptr);
        }
        current_module_sym = ASR::down_cast<ASR::symbol_t>(tmp0);
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Use)) continue;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        check_single_implicit_none(x);
        if (compiler_options.implicit_typing) {
            Location a_loc = x.base.base.loc;
            populate_implicit_dictionary(a_loc, implicit_dictionary);
            process_implicit_statements(x, implicit_dictionary);
            implicit_stack.push_back(implicit_dictionary);
        } else {
            for (size_t i=0; i<x.n_items; i++) {
                if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Implicit)) continue;
                if (!AST::is_a<AST::ImplicitNone_t>(*x.m_items[i])) {
                    diag.add(diag::Diagnostic(
                        "Implicit typing is not allowed, enable it by using --implicit-typing ",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.m_items[i]->base.loc})}));
                    throw SemanticAbort();
                }
            }
        }
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            // COMMON and EQUIVALENCE statements are visited after the other
            // declarations, as in the other scoping units.
            if (is_common_declaration(x.m_items[i]) ||
                    is_equivalence_declaration(x.m_items[i])) continue;
            try {
                if ( AST::is_a<AST::Interface_t>(*x.m_items[i]) ) {
                    std::map<std::string, ASR::ttype_t*> implicit_dictionary_copy = implicit_dictionary;
                    visit_decl_stmt(*x.m_items[i]);
                    implicit_dictionary = implicit_dictionary_copy;
                } else {
                    visit_decl_stmt(*x.m_items[i]);
                }
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!is_common_declaration(x.m_items[i])) continue;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        complete_common_blocks(x.m_items, x.n_items);
        report_untyped_attribute_symbols();
        validate_pending_protected();
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!is_equivalence_declaration(x.m_items[i])) continue;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        check_runtime_trait_locals();
        resolve_omp_threadprivate_vars(x.m_items, x.n_items);
        // Update access of use-associated ExternalSymbol entries based on the
        // final dflt_access (set by private/public statements processed above).
        // use statements are processed before private/public, so ExternalSymbols
        // may have been created with the wrong default access.
        for (auto &item : current_scope->get_scope()) {
            if (ASR::is_a<ASR::ExternalSymbol_t>(*item.second)) {
                ASR::ExternalSymbol_t *es = ASR::down_cast<ASR::ExternalSymbol_t>(item.second);
                // An import of a symbol nested in a generic or trait scope is
                // the compiler's own and stays private; no USE creates one.
                if (es->n_scope_names > 0) continue;
                if (assgnd_access.count(item.first)) {
                    es->m_access = assgnd_access[item.first];
                } else if (item.first.size() > 1 && item.first[0] == '~'
                           && assgnd_access.count(item.first.substr(1))) {
                    // When a name like "merge_config" is made public,
                    // also make the associated generic interface
                    // "~merge_config" public so that constructor
                    // overloads remain accessible.
                    es->m_access = assgnd_access[item.first.substr(1)];
                } else if (es->m_access != ASR::accessType::Private) {
                    // A private import is made by the compiler, not by a
                    // USE statement, and is not exported.
                    es->m_access = dflt_access;
                }
            } else if (ASR::is_a<ASR::GenericProcedure_t>(*item.second)) {
                // A generic imported by a USE statement.
                ASR::GenericProcedure_t *gp = ASR::down_cast<ASR::GenericProcedure_t>(item.second);
                if (assgnd_access.count(item.first)) {
                    gp->m_access = assgnd_access[item.first];
                } else if (item.first.size() > 1 && item.first[0] == '~'
                           && assgnd_access.count(item.first.substr(1))) {
                    gp->m_access = assgnd_access[item.first.substr(1)];
                } else {
                    gp->m_access = dflt_access;
                }
            } else if (ASR::is_a<ASR::CustomOperator_t>(*item.second)) {
                ASR::CustomOperator_t *co = ASR::down_cast<ASR::CustomOperator_t>(item.second);
                if (assgnd_access.count(item.first)) {
                    co->m_access = assgnd_access[item.first];
                } else {
                    co->m_access = dflt_access;
                }
            } else if (ASR::is_a<ASR::Trait_t>(*item.second)) {
                auto *contract = ASRUtils::trait_runtime_contract(item.second);
                if (contract && contract->m_anonymous) continue;
                ASR::down_cast<ASR::Trait_t>(item.second)->m_access =
                    assgnd_access.count(item.first)
                        ? assgnd_access[item.first] : dflt_access;
            } else if (ASR::is_a<ASR::Struct_t>(*item.second)) {
                // A derived type may precede the `public :: t` or default
                // `private` statement that sets its access. A generic type's
                // instance stays private to its unit.
                ASR::Struct_t *st = ASR::down_cast<ASR::Struct_t>(item.second);
                if (ASRUtils::generic_type_instance(*st)) continue;
                if (assgnd_access.count(item.first)) {
                    st->m_access = assgnd_access[item.first];
                } else {
                    st->m_access = dflt_access;
                }
            } else if (ASR::Template_t *package = ASRUtils::generic_type_package(item.second)) {
                // A generic type's accessibility is its definition's.
                ASRUtils::generic_type_definition(*package)->m_access =
                    assgnd_access.count(item.first) ? assgnd_access[item.first] : dflt_access;
            } else if (ASR::is_a<ASR::Variable_t>(*item.second)) {
                // A variable or parameter may precede a `public :: v` or
                // default `private` statement in the specification part.
                ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(item.second);
                if (assgnd_access.count(item.first)) {
                    v->m_access = assgnd_access[item.first];
                } else if (v->m_access != ASR::accessType::Private) {
                    v->m_access = dflt_access;
                }
            } else if (ASR::is_a<ASR::Function_t>(*item.second)) {
                ASR::Function_t *f = ASR::down_cast<ASR::Function_t>(item.second);
                if (assgnd_access.count(item.first)) {
                    f->m_access = assgnd_access[item.first];
                } else if (f->m_access != ASR::accessType::Private) {
                    f->m_access = dflt_access;
                }
            } else if (ASR::is_a<ASR::Enum_t>(*item.second)) {
                ASR::Enum_t *en = ASR::down_cast<ASR::Enum_t>(item.second);
                if (assgnd_access.count(item.first)) {
                    en->m_access = assgnd_access[item.first];
                } else if (en->m_access != ASR::accessType::Private) {
                    en->m_access = dflt_access;
                }
            }
        }
        for (auto &name : module_instantiated_symbols) {
            ASR::symbol_t *s = current_scope->get_symbol(name);
            if (s == nullptr) continue;
            ASR::accessType access = assgnd_access.count(name)
                ? assgnd_access[name] : dflt_access;
            if (ASR::is_a<ASR::Function_t>(*s)) {
                ASR::down_cast<ASR::Function_t>(s)->m_access = access;
            } else if (ASR::is_a<ASR::Struct_t>(*s)) {
                ASR::down_cast<ASR::Struct_t>(s)->m_access = access;
            }
        }
        module_instantiated_symbols.clear();
        // Module_t already exists, so persist before CONTAINS. Nested
        // procedures can then find these names via parent-scope mapping
        // lookup even while their own accumulator is isolated.
        external_procedures_mapping[get_hash(tmp0)] = external_procedures;
        validate_pending_contiguous();
        std::map<std::string, ASR::ttype_t*> module_implicit_dictionary;
        if (compiler_options.implicit_typing) {
            module_implicit_dictionary = implicit_dictionary;
        }
        for (size_t i=0; i<x.n_contains; i++) {
            bool current_storage_save = default_storage_save;
            default_storage_save = false;
            SymbolTable *host_scope = current_scope;
            try {
                visit_program_unit(*x.m_contains[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
                // An abort in the declarations of a procedure leaves its scope
                // current.
                current_scope = host_scope;
            }
            default_storage_save = current_storage_save;
        }
        if (compiler_options.implicit_typing) {
            implicit_stack.pop_back();
        }
        external_procedures = saved_external_procedures;
        // While the module is current, as for the bindings of its types.
        bind_inherent_implements();
        current_module_sym = nullptr;
        add_generic_procedures();
        add_overloaded_procedures();
        add_class_procedures();
        add_later_module_procedure_bindings();
        complete_trait_implementations();
        if (!resolve_deferred_generic_evidence()) {
            invalid_type_adoption_scopes.insert(current_scope);
        }
        add_generic_class_procedures();
        add_procedure_generic_class_procedures();
        resolve_proc_pointer_placeholders();
        resolve_pending_proc_ptr_inits();
        evaluate_postponed_calls_to_genericProcedure();
        try {
            add_assignment_procedures();
        } catch (SemanticAbort &) {
            if (!compiler_options.continue_compilation) throw;
        }
        // An entity of a module with errors may be missing because of them,
        // so the check runs only for a module without errors.
        if (x.class_type == AST::modType::Module &&
                count_errors() == n_errors_before) {
            check_access_stmt_names(x.m_items, x.n_items, to_lower(x.m_name),
                module_implicit_dictionary);
        }

        tmp = tmp0;
        // Add module dependencies
        R *m = ASR::down_cast2<R>(tmp);
        m->m_dependencies = current_module_dependencies.p;
        m->n_dependencies = current_module_dependencies.size();
        if (parent_scope->get_symbol(sym_name) != nullptr) {
            diag.add(diag::Diagnostic(
                "Module already defined",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {tmp->loc})}));
            throw SemanticAbort();
        }
        parent_scope->add_symbol(sym_name, ASR::down_cast<ASR::symbol_t>(tmp));
        current_scope = parent_scope;
        initialize_has_submodules(m);
        dflt_access = ASR::Public;
    }

    size_t count_errors() const {
        size_t n = 0;
        for (const auto &d : diag.diagnostics) {
            if (d.level == diag::Level::Error) n++;
        }
        return n;
    }

    // Each name in a PUBLIC or PRIVATE statement of a module shall be the
    // name of a variable, procedure (including one in an INTRINSIC
    // statement), derived type, named constant, namelist group or generic of
    // the module (including entities brought in by USE). Called once the
    // module, including its contained procedures and generics, is complete.
    // A name that implicit typing applies to declares an implicitly typed
    // variable, so it is not reported.
    void check_access_stmt_names(AST::decl_stmt_t **items, size_t n_items,
            const std::string &module_name,
            const std::map<std::string, ASR::ttype_t*> &module_implicit_dictionary) {
        // Procedures with the INTRINSIC attribute have no symbol of their own
        // in the module. An intrinsic procedure that a used module makes
        // public has no symbol here either, so an intrinsic procedure name
        // that a plain USE statement can bring in is accepted as well.
        auto is_fortran_intrinsic = [&](const std::string &name) {
            return !is_non_fortran_registry_intrinsic(name) &&
                (is_intrinsic_registry_function(name) ||
                 is_intrinsic_registry_subroutine(name) ||
                 intrinsic_procedures.is_intrinsic(name) ||
                 name == "dble" || name == "float" || name == "dfloat" ||
                 name == "loc");
        };
        std::set<std::string> intrinsic_names;
        bool use_without_only = false;
        for (size_t i = 0; i < n_items; i++) {
            if (AST::is_a<AST::Use_t>(*items[i])) {
                AST::Use_t *u = AST::down_cast<AST::Use_t>(items[i]);
                if (!u->m_only_present) {
                    use_without_only = true;
                }
            } else if (AST::is_a<AST::Declaration_t>(*items[i])) {
                AST::Declaration_t *d = AST::down_cast<AST::Declaration_t>(items[i]);
                for (size_t j = 0; j < d->n_attributes; j++) {
                    if (AST::is_a<AST::SimpleAttribute_t>(*d->m_attributes[j]) &&
                            AST::down_cast<AST::SimpleAttribute_t>(
                                d->m_attributes[j])->m_attr ==
                                AST::simple_attributeType::AttrIntrinsic) {
                        for (size_t k = 0; k < d->n_syms; k++) {
                            if (d->m_syms[k].m_name != nullptr) {
                                intrinsic_names.insert(to_lower(d->m_syms[k].m_name));
                            }
                        }
                        break;
                    }
                }
            }
        }
        bool undeclared = false;
        for (size_t i = 0; i < n_items; i++) {
            if (!AST::is_a<AST::Declaration_t>(*items[i])) continue;
            AST::Declaration_t *d = AST::down_cast<AST::Declaration_t>(items[i]);
            if (d->m_vartype != nullptr || d->n_attributes != 1 ||
                    !AST::is_a<AST::SimpleAttribute_t>(*d->m_attributes[0])) {
                continue;
            }
            AST::simple_attributeType attr = AST::down_cast<
                AST::SimpleAttribute_t>(d->m_attributes[0])->m_attr;
            if (attr != AST::simple_attributeType::AttrPublic &&
                    attr != AST::simple_attributeType::AttrPrivate) {
                continue;
            }
            std::string stmt = attr == AST::simple_attributeType::AttrPublic
                ? "public" : "private";
            for (size_t j = 0; j < d->n_syms; j++) {
                if (d->m_syms[j].m_name == nullptr) continue;
                // A defined input/output generic-spec, such as
                // write(formatted), is parsed as a name with a dimension; only
                // names are checked.
                if (d->m_syms[j].n_dim > 0) continue;
                std::string name = to_lower(d->m_syms[j].m_name);
                if (current_scope->get_symbol(name) != nullptr ||
                        intrinsic_names.count(name) > 0 ||
                        (use_without_only && is_fortran_intrinsic(name))) {
                    continue;
                }
                auto implicit_type = module_implicit_dictionary.find(
                    std::string(1, name[0]));
                if (implicit_type != module_implicit_dictionary.end() &&
                        implicit_type->second != nullptr) {
                    continue;
                }
                diag.add(diag::Diagnostic(
                    "'" + name + "' in a " + stmt + " statement is not "
                    "declared in module '" + module_name + "'",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("'" + name + "' is undeclared",
                            {d->m_syms[j].loc})}));
                undeclared = true;
            }
        }
        if (undeclared && !compiler_options.continue_compilation) {
            throw SemanticAbort();
        }
    }

    void visit_Module(const AST::Module_t &x) {
        if (AST::Module_t *lowered = lower_generic_type_module(al, x,
                generic_type_packages)) {
            visit_Module(*lowered);
            return;
        }
        IgnoreTkrScope ignore_tkr_scope(*this, false);
        in_module = true;
        visit_ModuleSubmoduleCommon<AST::Module_t, ASR::Module_t>(x);
        ASR::Module_t *m = ASR::down_cast<ASR::Module_t>(ASR::down_cast<ASR::symbol_t>(tmp));
        // Every undefined procedure pointer component target is reported
        // before compilation stops.
        bool undefined_forward_target = false;
        for (auto &pending : pending_proc_placeholders) {
            if (proc_placeholder_target(pending) != nullptr) {
                continue;
            }
            const std::string &name = pending.name;
            ASR::symbol_t *placeholder_sym = pending.placeholder;
            if (forward_procedure_targets.count(placeholder_sym) > 0) {
                diag.semantic_error_label("Variable '" + name
                    + "' is not declared", {placeholder_sym->base.loc},
                    "'" + name + "' is undeclared");
                undefined_forward_target = true;
            } else {
                diag.add(diag::Diagnostic(
                    "Interface '" + name + "' is referenced but not defined",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("Referenced here", {placeholder_sym->base.loc})
                    }));
            }
        }
        pending_proc_placeholders.clear();
        forward_procedure_targets.clear();
        deferred_procedure_component_values.clear();
        in_module = false;
        if (undefined_forward_target && !compiler_options.continue_compilation) {
            throw SemanticAbort();
        }
        if (invalid_type_adoption_scopes.erase(m->m_symtab)) {
            current_scope->erase_symbol(m->m_name);
            throw SemanticAbort();
        }
        // Postponed bounds are complete now; two missing bounds could have
        // compared equal when the trait declarations were first visited.
        try {
            for (const auto &entry : m->m_symtab->get_scope()) {
                if (ASR::is_a<ASR::Trait_t>(*entry.second)) {
                    auto *trait = ASR::down_cast<ASR::Trait_t>(entry.second);
                    check_trait_methods(*trait, trait->base.base.loc);
                }
            }
        } catch (const SemanticAbort &) {
            current_scope->erase_symbol(m->m_name);
            throw;
        }
    }

    void visit_Submodule(const AST::Submodule_t &x) {
        IgnoreTkrScope ignore_tkr_scope(*this, false);
        in_submodule = true;
        std::string ancestor_name = to_lower(x.m_id);
        std::string parent_name = x.m_parent_name
            ? ancestor_name + "@" + to_lower(x.m_parent_name)
            : ancestor_name;
        std::string qualified_name = ancestor_name + "@" + to_lower(x.m_name);
        visit_ModuleSubmoduleCommon<AST::Submodule_t, ASR::Module_t>(
            x, parent_name, qualified_name);
        pending_proc_placeholders.clear();
        deferred_procedure_component_values.clear();
        in_submodule = false;
    }

    void handle_save() {
        if (default_storage_save) {
            /*
                Iterate over all variables in the symbol table
                and set the storageType to Save
            */
            for (auto &it: current_scope->get_scope()) {
                ASR::symbol_t* sym = it.second;
                if (ASR::is_a<ASR::Variable_t>(*sym)) {
                    ASR::Variable_t* var = ASR::down_cast<ASR::Variable_t>(sym);
                    // A named constant (PARAMETER) must stay a constant
                    if (var->m_storage == ASR::storage_typeType::Parameter) continue;
                    var->m_storage = ASR::storage_typeType::Save;
                }
            }
            default_storage_save = false;
        }
    }

    void check_runtime_trait_dummies(ASR::Function_t &function) {
        bool invalid = false;
        if (ASRUtils::get_FunctionType(function)->m_pure &&
                (ASRUtils::has_trait_component_cleanup(function.m_symtab) ||
                 (function.m_return_var &&
                  !ASRUtils::is_trait_owner(ASRUtils::expr_type(function.m_return_var)) &&
                  ASRUtils::contains_trait_owner(ASRUtils::expr_type(function.m_return_var))))) {
            diag.semantic_error_label("runtime trait component cleanup with unchecked dynamic "
                "lifecycle effects is not allowed inside a pure procedure",
                {function.base.base.loc}, "");
            invalid = true;
        }
        if (function.m_return_var && ASR::is_a<ASR::TraitObjectType_t>(
                *ASRUtils::extract_type(ASRUtils::expr_type(function.m_return_var)))) {
            auto *result = ASRUtils::EXPR2VAR(function.m_return_var);
            auto *signature = ASRUtils::get_FunctionType(function);
            std::string message;
            if (!ASRUtils::is_trait_owner(result->m_type) ||
                    result->m_storage != ASR::storage_typeType::Default ||
                    result->m_presence != ASR::presenceType::Required ||
                    result->m_value_attr || result->m_symbolic_value || result->m_value ||
                    result->n_codims) {
                message = "runtime trait function results require uninitialized "
                    "scalar allocatable storage";
            } else if ((signature->m_abi != ASR::abiType::Source &&
                        signature->m_abi != ASR::abiType::ExternalUndefined) ||
                    ASRUtils::is_bare_implicit_interface(*signature)) {
                message = "runtime trait function results require the Fortran source ABI";
            } else if (signature->m_pure) {
                message = "runtime trait function results with unchecked dynamic "
                    "lifecycle effects are not allowed in pure procedures";
            }
            if (!message.empty()) {
                diag.semantic_error_label(message, {result->base.base.loc}, "");
                invalid = true;
            }
        }
        for (size_t i = 0; i < function.n_args; i++) {
            auto *symbol = ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::Var_t>(function.m_args[i])->m_v);
            if (!ASR::is_a<ASR::Variable_t>(*symbol)) continue;
            auto *dummy = ASR::down_cast<ASR::Variable_t>(symbol);
            if (dummy->m_intent == ASR::intentType::Out &&
                    ASRUtils::contains_trait_owner(dummy->m_type) &&
                    !ASRUtils::is_trait_owner(dummy->m_type) &&
                    ASRUtils::get_FunctionType(function)->m_pure) {
                diag.semantic_error_label("runtime trait component intent(out) cleanup with "
                    "unchecked dynamic lifecycle effects is not allowed inside a pure procedure",
                    {dummy->base.base.loc}, "");
                invalid = true;
            }
            if (dummy->m_value_attr && ASRUtils::contains_trait_owner(dummy->m_type) &&
                    !ASRUtils::is_trait_owner(dummy->m_type)) {
                diag.semantic_error_label("value dummies with runtime trait components "
                    "are not implemented yet", {dummy->base.base.loc}, "");
                invalid = true;
            }
            if (!ASR::is_a<ASR::TraitObjectType_t>(
                    *ASRUtils::extract_type(dummy->m_type))) continue;
            std::string message;
            bool slot = ASRUtils::is_trait_owner(dummy->m_type) ||
                ASRUtils::is_trait_array_owner(dummy->m_type);
            bool pointer = ASRUtils::is_trait_pointer(dummy->m_type);
            if ((!slot && !pointer && !ASR::is_a<ASR::TraitObjectType_t>(*dummy->m_type) &&
                    !ASRUtils::is_trait_array(dummy->m_type)) || dummy->n_codims) {
                message = "runtime trait objects currently require a scalar or "
                    "assumed-shape dummy";
            } else if (dummy->m_storage != ASR::storage_typeType::Default ||
                    dummy->m_symbolic_value || dummy->m_value) {
                message = "runtime trait dummies cannot have saved or initialized storage";
            } else if ((slot || pointer) && (dummy->m_presence != ASR::presenceType::Required ||
                    dummy->m_value_attr)) {
                message = pointer
                    ? "optional or value pointer runtime trait dummies are not implemented yet"
                    : "optional or value allocatable runtime trait dummies are not implemented yet";
            } else if ((slot || pointer) && ASRUtils::get_FunctionType(function)->m_abi ==
                    ASR::abiType::BindC) {
                message = pointer
                    ? "bind(c) pointer runtime trait dummies are not implemented yet"
                    : "bind(c) allocatable runtime trait dummies are not implemented yet";
            } else if (slot && dummy->m_intent == ASR::intentType::Out &&
                    ASRUtils::get_FunctionType(function)->m_pure) {
                message = "runtime trait intent(out) cleanup with unchecked dynamic "
                    "lifecycle effects is not allowed inside a pure procedure";
            } else if (pointer && dummy->m_intent == ASR::intentType::Out &&
                    ASRUtils::get_FunctionType(function)->m_pure) {
                message = "an intent(out) dummy of a pure procedure cannot be polymorphic";
            } else if (!slot && !pointer && ((dummy->m_intent != ASR::intentType::In &&
                        dummy->m_intent != ASR::intentType::InOut) ||
                    dummy->m_value_attr)) {
                message = "runtime trait dummies currently require intent(in) or "
                    "intent(inout) without value";
            } else if (ASRUtils::is_trait_array(dummy->m_type) &&
                    dummy->m_presence != ASR::presenceType::Required) {
                message = "optional runtime trait array dummies are not implemented yet";
            }
            if (!message.empty()) {
                diag.semantic_error_label(message, {dummy->base.base.loc}, "");
                invalid = true;
            }
        }
        if (ASRUtils::has_trait_out_cleanup(function) ||
                ASRUtils::has_trait_component_cleanup(function.m_symtab)) {
            function.m_side_effect_free = false;
            function.m_deterministic = false;
        }
        if (invalid) throw SemanticAbort();
    }

    // C1610 (J3/26-007r1, 16.3): within a template or templated procedure, or a
    // scoping unit nested therein, an entity that is not accessed by host or
    // use association shall not have the SAVE attribute. Each instantiation of
    // a template generates its own procedure, so a saved local has no defined
    // meaning: the standard does not say whether the state is shared between
    // instantiations or private to each one.
    //
    // The attribute arrives by several spellings -- an explicit SAVE attribute,
    // a SAVE statement naming the entity, a bare SAVE statement, and the
    // implicit SAVE of an initialized local -- which all end up as `Save`
    // storage on the variable. The template is therefore checked once it is
    // complete, rather than at each of those spellings, and the nested scoping
    // units are reached by walking into the contained procedures. Only entities
    // declared in the template are visited: one accessed by host association
    // lives in an enclosing scope, and a use-associated one is an external
    // symbol.
    void check_no_save_in_template(const SymbolTable *scope) {
        if (report_save_in_template(scope)) {
            throw SemanticAbort();
        }
    }

    // Reports every offending entity, rather than only the first, so that one
    // template does not have to be compiled repeatedly to find them all.
    // Returns whether anything was reported.
    bool report_save_in_template(const SymbolTable *scope) {
        bool found = false;
        for (auto &item: scope->get_scope()) {
            ASR::symbol_t *sym = item.second;
            if (ASR::is_a<ASR::Variable_t>(*sym)) {
                ASR::Variable_t *var = ASR::down_cast<ASR::Variable_t>(sym);
                // A dummy argument or a function result cannot have the SAVE
                // attribute anywhere, so only a local is diagnosed here.
                if (var->m_intent != ASR::intentType::Local) continue;
                if (var->m_storage != ASR::storage_typeType::Save) continue;
                diag.add(diag::Diagnostic(
                    "variable '" + std::string(var->m_name) + "' in a template "
                    "or templated procedure cannot have the save attribute",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {var->base.base.loc})}));
                found = true;
            } else if (ASR::is_a<ASR::Function_t>(*sym)) {
                // A procedure of the template, and in turn a procedure
                // contained in one, is a scoping unit nested in the template.
                // A nested template is left to its own visit, which reports it
                // before this walk runs.
                bool found_nested = report_save_in_template(
                    ASR::down_cast<ASR::Function_t>(sym)->m_symtab);
                found = found || found_nested;
            }
        }
        return found;
    }

    // Reports each procedure placeholder that no procedure replaced once
    // the scoping unit that declares it is complete.
    void report_unresolved_proc_placeholders() {
        for (auto &pending : pending_proc_placeholders) {
             if (proc_placeholder_target(pending) == nullptr) {
                 diag.add(diag::Diagnostic(
                    "Interface '" + pending.name + "' is referenced but not defined",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("Referenced here", {pending.placeholder->base.loc})
                    }));
             }
        }
        pending_proc_placeholders.clear();
        deferred_procedure_component_values.clear();
    }

    // Completes the interface blocks and procedure declarations of a
    // specification part once all of its declarations have been visited: a
    // generic interface can name a specific procedure declared after it.
    void finalize_interfaces() {
        // Build : Functions --> GenericProcedure(Interface) -> funcCall expression to GenericProcedure.
        add_generic_procedures();
        add_overloaded_procedures();
        evaluate_postponed_calls_to_genericProcedure();
        resolve_proc_pointer_placeholders();
        resolve_pending_proc_ptr_inits();
        report_unresolved_proc_placeholders();
        try {
            add_class_procedures();
            add_generic_class_procedures();
            add_procedure_generic_class_procedures();
        } catch (SemanticAbort &e) {
            if ( !compiler_options.continue_compilation ) throw e;
        }
    }

    void visit_Program(const AST::Program_t &x) {
        DeclaredUnitName declared_unit_name(declared_unit_names, x.m_name);
        IgnoreTkrScope ignore_tkr_scope(*this, false);
        // Check for multiple program units in the same file 
        program_count++;
        if (program_count == 1) {
            first_program_loc = x.base.base.loc;
        } else if (program_count >= 2) {
            diag.add(diag::Diagnostic(
            "More than one main program found",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("first main program defined here", {first_program_loc}),
                    diag::Label("second main program defined here", {x.base.base.loc})
                }
            ));
            return;
        }
        ScopingUnitScope scoping_unit_scope(*this, ScopingUnitKind::Program);
        PendingAttributeScope pending_attribute_scope(*this, x.m_items, x.n_items);
        ImplicitNoneScope implicit_none_scope(*this, x.m_items, x.n_items);
        SymbolTable *parent_scope = current_scope;
        current_scope = al.make_new<SymbolTable>(parent_scope);
        ASR::asr_t *tmp0 = ASR::make_Program_t(
            al, x.base.base.loc,
            /* a_symtab */ current_scope,
            /* a_name */ s2c(al, to_lower(x.m_name)),
            /* a_dependencies */ nullptr,
            /* n_dependencies */ 0,
            /* a_body */ nullptr,
            /* n_body */ 0,
            /* a_global_init */ nullptr,
            /* m_start_name */ x.m_start_name ? x.m_start_name : nullptr,
            /* m_end_name */ x.m_end_name ? x.m_end_name : nullptr);
        record_procedure_references(current_scope, x.m_items, x.n_items);
        ContainedProcedureScope contained_procedures(*this, x.m_contains, x.n_contains);
        EntryArgsScope entry_args(*this, x.m_items, x.n_items);
        ClassProcedureScope class_procedure_scope(*this);
        GenericClassProcedureScope generic_class_procedure_scope(*this);
        std::vector<std::string> saved_explicit_intrinsic_procedures = explicit_intrinsic_procedures;
        explicit_intrinsic_procedures.clear();
        // Isolate this program's externals from a previous program unit.
        std::vector<std::string> saved_external_procedures = external_procedures;
        external_procedures.clear();
        generic_procedures.clear();
        assgn_proc_names_locations.clear();
        current_module_dependencies.reserve(al, 4);
        Vec<size_t> procedure_decl_indices; procedure_decl_indices.reserve(al, 0);
        
        simd_variables.clear();
        bool is_global_save_enabled_copy = is_global_save_enabled;
        std::set<std::string> explicit_save_symbols_copy = explicit_save_symbols;
        check_if_global_save_is_enabled( x );
        in_program = true;
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Use)) continue;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }

        check_single_implicit_none(x);
        if (compiler_options.implicit_typing) {
            Location a_loc = x.base.base.loc;
            populate_implicit_dictionary(a_loc, implicit_dictionary);
            process_implicit_statements(x, implicit_dictionary);
        } else {
            for (size_t i=0; i<x.n_items; i++) {
                if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Implicit)) continue;
                if (!AST::is_a<AST::ImplicitNone_t>(*x.m_items[i])) {
                    diag.add(diag::Diagnostic(
                        "Implicit typing is not allowed, enable it by using --implicit-typing ",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.m_items[i]->base.loc})}));
                    if ( !compiler_options.continue_compilation ) throw SemanticAbort();
                }
            }
        }
        
        // The COMMON statements below are visited only after the other
        // declarations, so what they place in a common block is collected
        // here, while an array bound or a character length of this
        // specification part may still name one of those objects.
        CommonBlockObjectsScope common_block_objects(*this, x.m_items, x.n_items);
        for (size_t i=0; i<x.n_items; i++) {
            if (AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Statement)) {
                if (!AST::is_a<AST::Format_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::Entry_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::DataStmt_t>(*x.m_items[i])) {
                    seen_executable_stmt_for_ignore_tkr = true;
                }
                continue;
            }
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (is_equivalence_declaration(x.m_items[i])) continue;
            if (is_common_declaration(x.m_items[i])) continue;
            if (has_interface_declared_later(x.m_items, i, x.n_items,
                    &contained_procedures)) {
                procedure_decl_indices.push_back(al, i);
                continue;
            }
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!is_common_declaration(x.m_items[i])) continue;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        complete_common_blocks(x.m_items, x.n_items);
        report_untyped_attribute_symbols();
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!is_equivalence_declaration(x.m_items[i])) continue;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        // The assignment(=) blocks of the internal procedures are not the program's.
        std::vector<std::pair<std::string, Location>> program_assgn_proc_names_locations
            = assgn_proc_names_locations;
        // An internal procedure without an IMPLICIT statement has the
        // implicit typing rules of the program (F2018 8.7 p4), as a module
        // procedure has those of its module.
        validate_pending_contiguous();
        if (compiler_options.implicit_typing) {
            implicit_stack.push_back(implicit_dictionary);
        }
        for (size_t i=0; i<x.n_contains; i++) {
            bool current_storage_save = default_storage_save;
            default_storage_save = false;
            // An internal procedure leaves its own implicit typing rules.
            std::map<std::string, ASR::ttype_t*> implicit_dictionary_copy = implicit_dictionary;
            SymbolTable *host_scope = current_scope;
            try {
                visit_program_unit(*x.m_contains[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
                // An abort in the declarations of a procedure leaves its scope
                // current.
                current_scope = host_scope;
            }
            implicit_dictionary = implicit_dictionary_copy;
            default_storage_save = current_storage_save;
        }
        if (compiler_options.implicit_typing) {
            implicit_stack.pop_back();
        }
        assgn_proc_names_locations = program_assgn_proc_names_locations;
        for (size_t i : procedure_decl_indices) {
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        process_simd_variables();
        ASR::Program_t *program = ASR::down_cast2<ASR::Program_t>(tmp0);
        program->m_dependencies = current_module_dependencies.p;
        program->n_dependencies = current_module_dependencies.size();
        std::string sym_name = to_lower(x.m_name);
        if (parent_scope->get_symbol(sym_name) != nullptr) {
            diag.add(diag::Diagnostic(
                "Program already defined",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {tmp0->loc})}));
            throw SemanticAbort();
        }
        handle_save();
        check_runtime_trait_locals();
        bind_inherent_implements();
        resolve_omp_threadprivate_vars(x.m_items, x.n_items);
        finalize_interfaces();
        try {
            complete_trait_implementations();
            if (!resolve_deferred_generic_evidence()) {
                invalid_type_adoption_scopes.insert(current_scope);
            }
        } catch (SemanticAbort &e) {
            if ( !compiler_options.continue_compilation ) throw e;
        }
        try {
            add_assignment_procedures();
        } catch (SemanticAbort &e) {
            if ( !compiler_options.continue_compilation ) throw e;
        }
        in_program = false;
        tmp = tmp0;
        bool invalid_adoption = invalid_type_adoption_scopes.erase(current_scope) > 0;
        if (!invalid_adoption) {
            parent_scope->add_symbol(sym_name, ASR::down_cast<ASR::symbol_t>(tmp));
        }
        current_scope = parent_scope;
        if (invalid_adoption) throw SemanticAbort();

        // print_implicit_dictionary(implicit_dictionary);
        // get hash of the function and add it to the implicit_mapping
        if (compiler_options.implicit_typing) {
            uint64_t hash = get_hash(tmp);

            implicit_mapping[hash] = implicit_dictionary;

            implicit_dictionary.clear();
        }

        // populate the external_procedures_mapping
        uint64_t hash = get_hash(tmp);
        external_procedures_mapping[hash] = external_procedures;
        external_procedures = saved_external_procedures;
        explicit_intrinsic_procedures_mapping[hash] = explicit_intrinsic_procedures;
        explicit_intrinsic_procedures = saved_explicit_intrinsic_procedures;

        is_global_save_enabled = is_global_save_enabled_copy;
        explicit_save_symbols = explicit_save_symbols_copy;
    }

    bool subroutine_contains_entry_function(std::string subroutine_name, AST::decl_stmt_t** body, size_t n_body) {
        bool contains_entry_function = false;
        for (size_t i=0; i<n_body; i++) {
            if (!AST::is_executable_stmt(*body[i])) continue;
            if (AST::is_a<AST::Entry_t>(*body[i])) {
                contains_entry_function = true;
                AST::Entry_t* entry = AST::down_cast<AST::Entry_t>(body[i]);
                std::string entry_name = to_lower(entry->m_name);
                entry_functions[subroutine_name][entry_name] = std::vector<AST::decl_stmt_t*>();
                for(size_t i = 0; i < entry->n_args; i++) {
                    entry_function_args[entry_name].push_back(entry->m_args[i]);
                }
            } else {
                if (contains_entry_function) {
                    for(auto &it: entry_functions[subroutine_name]) {
                        it.second.push_back(body[i]);
                    }
                }
            }
        }
        return contains_entry_function;
    }

    void update_duplicated_nodes(Allocator &al, SymbolTable *current_scope) {
        class UpdateDuplicatedNodes : public PassUtils::PassVisitor<UpdateDuplicatedNodes>
        {
            public:
            SymbolTable* scope = current_scope;
            SymbolTable* correct_scope = nullptr;
            UpdateDuplicatedNodes(Allocator &al) : PassVisitor(al, nullptr) {}

            void visit_FunctionCall(const ASR::FunctionCall_t& x) {
                ASR::FunctionCall_t* func_call = (ASR::FunctionCall_t*)(&x);
                if (scope->counter == correct_scope->counter) {
                    std::string func_call_name = ASRUtils::symbol_name(func_call->m_name);
                    ASR::symbol_t* sym = correct_scope->resolve_symbol(func_call_name);
                    if (sym) {
                        func_call->m_name = correct_scope->resolve_symbol(func_call_name);
                    }
                    std::string func_call_origin_name = ASRUtils::symbol_name(func_call->m_original_name);
                    sym = correct_scope->resolve_symbol(func_call_origin_name);
                    if (sym) {
                        func_call->m_original_name = correct_scope->resolve_symbol(func_call_origin_name);
                    }
                }
                for (size_t i=0; i<x.n_args; i++) {
                    this->visit_call_arg(x.m_args[i]);
                }
                this->visit_ttype(*x.m_type);
                if (x.m_value) {
                    this->visit_expr(*x.m_value);
                }
                if (x.m_dt) {
                    this->visit_expr(*x.m_dt);
                }
            }

            void visit_Var(const ASR::Var_t& x) {
                if (scope && scope->counter == correct_scope->counter) {
                    ASR::Var_t* var = (ASR::Var_t*)(&x);
                    ASR::symbol_t* sym = var->m_v;
                    std::string sym_name = ASRUtils::symbol_name(sym);

                    ASR::symbol_t* sym_in_scope = scope->resolve_symbol(sym_name);
                    var->m_v = sym_in_scope;
                }
            }

            void visit_Function(const ASR::Function_t& x) {
                ASR::Function_t* func = (ASR::Function_t*)(&x);
                SymbolTable* parent_scope = scope;
                scope = func->m_symtab;
                if (func->m_symtab->counter == correct_scope->counter) {
                    for (size_t i = 0; i < func->n_body; i++) {
                        this->visit_stmt(*func->m_body[i]);
                    }
                    if (func->m_return_var) {
                        this->visit_expr(*func->m_return_var);
                    }
                }
                for (auto &item: func->m_symtab->get_scope()) {
                    this->visit_symbol(*item.second);
                }
                scope = parent_scope;
            }
        };

        UpdateDuplicatedNodes v(al);
        v.correct_scope = current_scope;
        SymbolTable *tu_symtab = ASRUtils::get_tu_symtab(current_scope);
        ASR::asr_t* asr_ = tu_symtab->asr_owner;
        ASR::TranslationUnit_t* tu = ASR::down_cast2<ASR::TranslationUnit_t>(asr_);
        v.visit_TranslationUnit(*tu);
    }

    void create_template_entry_function(const Location &loc, std::string function_name, std::vector<AST::arg_t> &vector_args,
                                        bool is_master = false, const std::vector<std::string> &result_names = {},
                                        std::string result_name = "") {
        SetChar current_function_dependencies_copy = current_function_dependencies;
        current_function_dependencies.clear(al);

        ASR::accessType s_access = dflt_access;
        ASR::deftypeType deftype = ASR::deftypeType::Implementation;

        SymbolTable *old_scope = current_scope;
        SymbolTable *parent_scope = current_scope->parent;
        current_scope = al.make_new<SymbolTable>(parent_scope);

        ASRUtils::SymbolDuplicator symbol_duplicator(al);
        std::vector<std::string> copy_external_procedure = external_procedures;
        external_procedures.clear();
        for( auto item: old_scope->get_scope() ) {
            symbol_duplicator.duplicate_symbol(item.second, current_scope);
            bool is_external = check_is_external(item.first, old_scope);
            if (is_external) {
                external_procedures.push_back(item.first);
            }
        }

        if (is_master) {
            // Create integer variable "entry__lcompilers"
            ASR::ttype_t* int_type = ASRUtils::TYPE(ASR::make_Integer_t(al, loc, compiler_options.po.default_integer_kind));
            ASR::symbol_t* entry_lcompilers_sym = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(al,
                                                loc, current_scope, s2c(al, "entry__lcompilers"), nullptr, 0,
                                                ASR::intentType::In, nullptr, nullptr, ASR::storage_typeType::Default,
                                                int_type, nullptr, ASR::abiType::Source, ASR::accessType::Public, ASR::presenceType::Required,
                                                false));
            current_scope->add_symbol("entry__lcompilers", entry_lcompilers_sym);
        }

        std::vector<std::string> current_procedure_args_copy = current_procedure_args;
        current_procedure_args.clear();
        bool has_alternate_returns = false;
        for (auto it: vector_args) {
            char *arg = it.m_arg;
            if (arg) {
                current_procedure_args.push_back(to_lower(arg));
            } else {
                has_alternate_returns = true;
            }
        }
        if (has_alternate_returns) {
            current_procedure_args.push_back("__lfortran_alt_ret");
            if (current_scope->get_symbol("__lfortran_alt_ret") == nullptr) {
                ASR::ttype_t* int_type = ASRUtils::TYPE(ASR::make_Integer_t(al, loc, compiler_options.po.default_integer_kind));
                ASR::symbol_t* alt_ret_sym = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(al,
                    loc, current_scope, s2c(al, "__lfortran_alt_ret"), nullptr, 0,
                    ASR::intentType::Out, nullptr, nullptr, ASR::storage_typeType::Default,
                    int_type, nullptr, ASR::abiType::Source, ASR::accessType::Public, ASR::presenceType::Required,
                    false));
                current_scope->add_symbol("__lfortran_alt_ret", alt_ret_sym);
            }
        }

        Vec<ASR::expr_t*> args;
        args.reserve(al, vector_args.size());
        for (auto it: vector_args) {
            char *arg = it.m_arg;
            if (!arg) continue;
            std::string arg_s = to_lower(arg);
            if (current_scope->get_symbol(arg_s) == nullptr) {
                if (arg_s == "__lfortran_alt_ret") {
                    ASR::ttype_t* int_type = ASRUtils::TYPE(ASR::make_Integer_t(al, loc, compiler_options.po.default_integer_kind));
                    ASR::symbol_t* alt_ret_sym = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(al,
                        loc, current_scope, s2c(al, "__lfortran_alt_ret"), nullptr, 0,
                        ASR::intentType::Out, nullptr, nullptr, ASR::storage_typeType::Default,
                        int_type, nullptr, ASR::abiType::Source, ASR::accessType::Public, ASR::presenceType::Required,
                        false));
                    current_scope->add_symbol("__lfortran_alt_ret", alt_ret_sym);
                } else {
                    declare_undeclared_dummy_arg(arg_s, it.loc,
                        old_scope->counter, false);
                }
            }
            ASR::symbol_t *var = current_scope->get_symbol(arg_s);
            args.push_back(al, ASRUtils::EXPR(ASR::make_Var_t(al, it.loc,
                var)));
        }
        if (has_alternate_returns) {
            ASR::symbol_t *alt_var = current_scope->get_symbol("__lfortran_alt_ret");
            if (alt_var == nullptr) {
                // Already added via regular arg handling above
            } else {
                args.push_back(al, ASRUtils::EXPR(ASR::make_Var_t(al, loc, alt_var)));
            }
        }

        current_procedure_abi_type = ASR::abiType::Source;

        SetChar func_deps;
        func_deps.reserve(al, current_function_dependencies.size());
        for( auto& itr: current_function_dependencies ) {
            func_deps.push_back(al, s2c(al, itr));
        }

        // Rebind Var references inside duplicated array dimension expressions
        // from old_scope to current_scope before building FunctionType_t so
        // FunctionParam indices are computed against current_scope's arguments.
        struct RebindEntryDimVars : public ASR::BaseWalkVisitor<RebindEntryDimVars> {
            SymbolTable *old_scope;
            SymbolTable *new_scope;
            RebindEntryDimVars(SymbolTable *old_s, SymbolTable *new_s)
                : old_scope(old_s), new_scope(new_s) {}
            void visit_Var(const ASR::Var_t &x) {
                ASR::Var_t &v = const_cast<ASR::Var_t&>(x);
                if (v.m_v && ASRUtils::symbol_parent_symtab(v.m_v) == old_scope) {
                    std::string name = ASRUtils::symbol_name(v.m_v);
                    if (ASR::symbol_t *s = new_scope->resolve_symbol(name)) {
                        v.m_v = s;
                    }
                }
            }
        };
        RebindEntryDimVars rebind_dims(old_scope, current_scope);
        for (auto &item: current_scope->get_scope()) {
            if (ASR::is_a<ASR::Variable_t>(*item.second)) {
                ASR::Variable_t* var = ASR::down_cast<ASR::Variable_t>(item.second);
                if (var->m_type) {
                    rebind_dims.visit_ttype(*var->m_type);
                }
                if (var->m_symbolic_value) {
                    rebind_dims.visit_expr(*var->m_symbolic_value);
                }
                if (var->m_value) {
                    rebind_dims.visit_expr(*var->m_value);
                }
                if (std::find(current_procedure_args.begin(), current_procedure_args.end(), item.first) != current_procedure_args.end()) {
                    var->m_intent = ASR::intentType::Unspecified;
                } else {
                    var->m_ignore_tkr = nullptr;
                }
            }
        }

        // An entry returns its own result variable; the master takes them all as arguments.
        ASR::expr_t* return_var_expr = nullptr;
        for (auto &name: result_names) {
            ASR::symbol_t* result = current_scope->get_symbol(name);
            if (name == result_name) {
                ASR::down_cast<ASR::Variable_t>(result)->m_intent = ASR::intentType::ReturnVar;
                return_var_expr = ASRUtils::EXPR(ASR::make_Var_t(al, loc, result));
            } else if (!is_master) {
                ASR::down_cast<ASR::Variable_t>(result)->m_intent = ASR::intentType::Local;
            }
        }

        ASR::asr_t* tmp_ = ASRUtils::make_Function_t_util(
            al, loc,
            /* a_symtab */ current_scope,
            /* a_name */ s2c(al, to_lower(function_name)),
            func_deps.p, func_deps.size(),
            /* a_args */ args.p,
            /* n_args */ args.size(),
            /* a_body */ nullptr,
            /* n_body */ 0,
            return_var_expr,
            current_procedure_abi_type,
            s_access, deftype, nullptr,
            false, false, false, false, false,
            nullptr, 0,
            is_requirement,
            /* m_deterministic */ (deftype == ASR::deftypeType::Implementation),
            /* m_side_effect_free */ (deftype == ASR::deftypeType::Implementation));
        parent_scope->add_symbol(function_name, ASR::down_cast<ASR::symbol_t>(tmp_));

        for (auto &item: current_scope->get_scope()) {
            if (ASR::is_a<ASR::Function_t>(*item.second)) {
                ASR::Function_t* func = ASR::down_cast<ASR::Function_t>(current_scope->resolve_symbol(item.first));
                update_duplicated_nodes(al, func->m_symtab);
            }
        }

        if (!is_master) {
            remove_unused_assumed_length_locals(current_scope);
        }

        // populate the external_procedures_mapping and implicit_mapping
        uint64_t hash = get_hash(tmp_);
        external_procedures_mapping[hash] = external_procedures;
        if (compiler_options.implicit_typing) {
            implicit_mapping[hash] = implicit_dictionary;
        }

        current_scope = old_scope;
        current_function_dependencies = current_function_dependencies_copy;
        external_procedures = copy_external_procedure;
        current_procedure_args = current_procedure_args_copy;
    }

    static void remove_unused_assumed_length_locals(SymbolTable *scope) {
        std::vector<std::string> to_erase;
        for (auto &item : scope->get_scope()) {
            if (!ASR::is_a<ASR::Variable_t>(*item.second)) continue;
            ASR::Variable_t *var = ASR::down_cast<ASR::Variable_t>(item.second);
            if (var->m_intent == ASR::intentType::Local &&
                    var->m_storage != ASR::storage_typeType::Parameter &&
                    !ASRUtils::is_pointer(var->m_type) &&
                    ASRUtils::is_character(*var->m_type)) {
                ASR::String_t *str = ASR::down_cast<ASR::String_t>(
                    ASRUtils::extract_type(var->m_type));
                if (str->m_len_kind == ASR::AssumedLength) {
                    to_erase.push_back(item.first);
                }
            }
        }
        for (const auto &name : to_erase) {
            scope->erase_symbol(name);
        }
    }

    template <typename T>
    std::vector<AST::arg_t> perform_argument_mapping(const T& x, std::string sym_name,
            const std::vector<std::string> &result_names = {}) {
        // create master function
        std::vector<std::string> arg_names;
        bool has_alt_returns = false;
        for(size_t i = 0; i < x.n_args; i++) {
            if (x.m_args[i].m_arg) {
                arg_names.push_back(x.m_args[i].m_arg);
            } else {
                has_alt_returns = true;
            }
        }
        for(auto &it: entry_functions[sym_name]) {
            for(auto &arg: entry_function_args[it.first]) {
                if (arg.m_arg) {
                    arg_names.push_back(arg.m_arg);
                } else {
                    has_alt_returns = true;
                }
            }
        }
        arg_names.insert(arg_names.end(), result_names.begin(), result_names.end());
        std::set<std::string> s(arg_names.begin(), arg_names.end());
        std::vector<std::string> arg_names_unique(s.begin(), s.end());
        if (has_alt_returns) {
            arg_names_unique.push_back("__lfortran_alt_ret");
        }
        arg_names_unique.insert(arg_names_unique.begin(), "entry__lcompilers");

        for (size_t i = 0; i < x.n_args; i++){
            AST::arg_t arg = x.m_args[i];
            if (!arg.m_arg) {
                // Map alternate return to __lfortran_alt_ret
                auto it = std::find(arg_names_unique.begin(), arg_names_unique.end(), std::string("__lfortran_alt_ret"));
                if (it != arg_names_unique.end()) {
                    int index = static_cast<int>(std::distance(arg_names_unique.begin(), it));
                    if (entry_function_arguments_mapping.find(sym_name) == entry_function_arguments_mapping.end()) {
                        entry_function_arguments_mapping[sym_name] = std::vector<int>();
                    }
                    entry_function_arguments_mapping[sym_name].push_back(index);
                }
                continue;
            }
            // find index of arg in arg_names_unique
            auto it = std::find(arg_names_unique.begin(), arg_names_unique.end(), std::string(arg.m_arg));
            if (it != arg_names_unique.end()) {
                int index = static_cast<int>(std::distance(arg_names_unique.begin(), it));
                if (entry_function_arguments_mapping.find(sym_name) == entry_function_arguments_mapping.end()) {
                    entry_function_arguments_mapping[sym_name] = std::vector<int>();
                }
                entry_function_arguments_mapping[sym_name].push_back(index);
            }
        }
        for(auto &it: entry_functions[sym_name]) {
            for(auto &arg: entry_function_args[it.first]) {
                if (!arg.m_arg) {
                    // Map alternate return to __lfortran_alt_ret
                    auto it2 = std::find(arg_names_unique.begin(), arg_names_unique.end(), std::string("__lfortran_alt_ret"));
                    if (it2 != arg_names_unique.end()) {
                        int index = static_cast<int>(std::distance(arg_names_unique.begin(), it2));
                        if (entry_function_arguments_mapping.find(it.first) == entry_function_arguments_mapping.end()) {
                            entry_function_arguments_mapping[it.first] = std::vector<int>();
                        }
                        entry_function_arguments_mapping[it.first].push_back(index);
                    }
                    continue;
                }
                // find index of arg in arg_names_unique
                auto it2 = std::find(arg_names_unique.begin(), arg_names_unique.end(), std::string(arg.m_arg));
                if (it2 != arg_names_unique.end()) {
                    int index = static_cast<int>(std::distance(arg_names_unique.begin(), it2));
                    if (entry_function_arguments_mapping.find(it.first) == entry_function_arguments_mapping.end()) {
                        entry_function_arguments_mapping[it.first] = std::vector<int>();
                    }
                    entry_function_arguments_mapping[it.first].push_back(index);
                }
            }
        }
        // Every entry passes all the result variables to the master.
        for (auto &result: result_names) {
            int index = static_cast<int>(std::distance(arg_names_unique.begin(),
                std::find(arg_names_unique.begin(), arg_names_unique.end(), result)));
            entry_function_arguments_mapping[sym_name].push_back(index);
            for (auto &it: entry_functions[sym_name]) {
                entry_function_arguments_mapping[it.first].push_back(index);
            }
        }
        std::vector<AST::arg_t> master_args;
        for (auto &arg: arg_names_unique) {
            AST::arg_t a; a.loc = x.base.base.loc; a.m_arg = s2c(al, arg); master_args.push_back(a);
        }

        return master_args;
    }

    void visit_Procedure(const AST::Procedure_t &x) {
        IgnoreTkrScope ignore_tkr_scope(*this, true);
        ASR::Module_t* interface_module = ASR::down_cast<ASR::Module_t>(current_module_sym);
        SymbolTable* tu_symtab = current_scope->get_tu_scope();
        std::string proc_name = to_lower(std::string(x.m_name));

        ASR::Function_t* proc_interface = nullptr;
        while (proc_interface == nullptr) {
            for (auto &item : interface_module->m_symtab->get_scope()) {
                if (ASR::is_a<ASR::Function_t>(*item.second) &&
                        std::string(ASR::down_cast<ASR::Function_t>(
                            item.second)->m_name) == proc_name) {
                    proc_interface = ASR::down_cast<ASR::Function_t>(item.second);
                    break;
                }
                if (ASR::is_a<ASR::GenericProcedure_t>(*item.second)) {
                    ASR::GenericProcedure_t* gp = ASR::down_cast<ASR::GenericProcedure_t>(item.second);
                    for (size_t i = 0; i < gp->n_procs; i++) {
                        if (ASR::is_a<ASR::Function_t>(*gp->m_procs[i]) &&
                                std::string(ASRUtils::symbol_name(gp->m_procs[i])) == proc_name) {
                            proc_interface = ASR::down_cast<ASR::Function_t>(gp->m_procs[i]);
                            break;
                        }
                    }
                    if (proc_interface) break;
                }
            }
            if (proc_interface || !interface_module->m_parent_module) break;
            interface_module = ASR::down_cast<ASR::Module_t>(
                tu_symtab->get_symbol(std::string(interface_module->m_parent_module)));
        }

        if (proc_interface == nullptr) {
            diag.add(diag::Diagnostic(
                "Procedure '" + to_lower(std::string(x.m_name)) + "' must be declared within a generic module interface",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }

        PendingAttributeScope pending_attribute_scope(*this, x.m_items, x.n_items);
        SymbolTable* parent_scope = current_scope;
        current_scope = al.make_new<SymbolTable>(parent_scope);
        record_procedure_references(current_scope, x.m_items, x.n_items);

        ASRUtils::SymbolDuplicator symbol_duplicator(al);
        ASRUtils::ExprStmtWithScopeDuplicator exprstmt_duplicator(al, current_scope);
        symbol_duplicator.duplicate_SymbolTable(proc_interface->m_symtab, current_scope);
        // Fix m_type_declaration references that point to symbols in the
        // parent module. After duplication, these still point to the original
        // symbols which are not serialized into the submodule's .smod file.
        // Redirect them to the corresponding ExternalSymbol in the submodule.
        if (in_submodule) {
            for (auto &item : current_scope->get_scope()) {
                if (ASR::is_a<ASR::Variable_t>(*item.second)) {
                    ASR::Variable_t *var = ASR::down_cast<ASR::Variable_t>(item.second);
                    if (var->m_type_declaration != nullptr) {
                        std::string type_decl_name = ASRUtils::symbol_name(var->m_type_declaration);
                        ASR::symbol_t *local_sym = current_scope->get_symbol(type_decl_name);
                        if (local_sym == nullptr) {
                            // Create ExternalSymbol in the submodule for the type declaration
                            ASR::symbol_t *orig_sym = ASRUtils::symbol_get_past_external(
                                var->m_type_declaration);
                            if (!orig_sym) {
                                ASR::symbol_t *resolved = parent_scope->resolve_symbol(type_decl_name);
                                if (!resolved) {
                                    // Abstract interfaces are skipped by import_all when
                                    // importing into a submodule scope; fall back to
                                    // searching the parent module's symbol table directly.
                                    resolved = interface_module->m_symtab->get_symbol(type_decl_name);
                                }
                                orig_sym = resolved
                                    ? ASRUtils::symbol_get_past_external(resolved) : nullptr;
                            }
                            if (orig_sym) {
                                local_sym = ASRUtils::import_symbol(al, orig_sym,
                                    current_scope, dflt_access, "1_");
                            }
                        }
                        if (local_sym != nullptr && local_sym != var->m_type_declaration) {
                            var->m_type_declaration = local_sym;
                        }
                    }
                }
            }
        }
        Vec<ASR::expr_t*> new_func_args;
        new_func_args.reserve(al, proc_interface->n_args);
        for (size_t i=0;i<proc_interface->n_args;i++) {
            new_func_args.push_back(al, exprstmt_duplicator.duplicate_expr(proc_interface->m_args[i]));
        }
        ASR::expr_t* new_func_return_var = exprstmt_duplicator.duplicate_expr(proc_interface->m_return_var);
        ASR::ttype_t* new_func_signature = exprstmt_duplicator.duplicate_ttype(proc_interface->m_function_signature);

        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Use)) continue;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        check_single_implicit_none(x);
        if (compiler_options.implicit_typing) {
            Location a_loc = x.base.base.loc;
            populate_implicit_dictionary(a_loc, implicit_dictionary);
            process_implicit_statements(x, implicit_dictionary);
        } else {
            for (size_t i=0; i<x.n_items; i++) {
                if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Implicit)) continue;
                if (!AST::is_a<AST::ImplicitNone_t>(*x.m_items[i])) {
                    diag.add(diag::Diagnostic(
                        "Implicit typing is not allowed, enable it by using --implicit-typing ",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.m_items[i]->base.loc})}));
                    throw SemanticAbort();
                }
            }
        }
        is_Function = true;
        bool old_in_Subroutine = in_Subroutine;
        in_Subroutine = true;
        for (size_t i=0; i<x.n_items; i++) {
            if (AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Statement)) {
                if (!AST::is_a<AST::Format_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::Entry_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::DataStmt_t>(*x.m_items[i])) {
                    seen_executable_stmt_for_ignore_tkr = true;
                }
                continue;
            }
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!AST::is_a<AST::Require_t>(*x.m_items[i])) {
                try {
                    visit_decl_stmt(*x.m_items[i]);
                } catch (SemanticAbort &e) {
                    if ( !compiler_options.continue_compilation ) throw e;
                }
            }
        }
        in_Subroutine = old_in_Subroutine;
        is_Function = false;
        validate_pending_contiguous();
        process_ignore_tkr_directives(
            ASRUtils::get_FunctionType(proc_interface)->m_abi, &new_func_args);
        report_untyped_attribute_symbols();
        // The internal procedures start from this procedure's implicit
        // typing rules (F2018 8.7 p4).
        if (compiler_options.implicit_typing) {
            implicit_stack.push_back(implicit_dictionary);
        }
        for (size_t i=0; i<x.n_contains; i++) {
            bool current_storage_save = default_storage_save;
            default_storage_save = false;
            std::map<std::string, ASR::ttype_t*> implicit_dictionary_copy = implicit_dictionary;
            SymbolTable *host_scope = current_scope;
            try {
                visit_program_unit(*x.m_contains[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
                // An abort in the declarations of a procedure leaves its scope
                // current.
                current_scope = host_scope;
            }
            implicit_dictionary = implicit_dictionary_copy;
            default_storage_save = current_storage_save;
        }
        if (compiler_options.implicit_typing) {
            implicit_stack.pop_back();
        }

        tmp = ASR::make_Function_t(al, x.base.base.loc, current_scope,
                                   proc_interface->m_name,
                                   new_func_signature,
                                   nullptr, 0,
                                   new_func_args.p,
                                   new_func_args.size(),
                                   nullptr, 0,
                                   new_func_return_var,
                                   proc_interface->m_access,
                                   proc_interface->m_deterministic,
                                   proc_interface->m_side_effect_free,
                                   nullptr, nullptr, nullptr,
                                   // A `module procedure` body is written by
                                   // the user; its name location comes from
                                   // the interface declaration.
                                   proc_interface->m_start_name,
                                   proc_interface->m_end_name);
        ASR::Function_t* new_func = ASR::down_cast<ASR::Function_t>(ASR::down_cast<ASR::symbol_t>(tmp));
        ASR::FunctionType_t* func_type = ASR::down_cast<ASR::FunctionType_t>(new_func->m_function_signature);
        ASR::FunctionType_t* iface_type = ASRUtils::get_FunctionType(proc_interface);
        if (iface_type != nullptr &&
            (iface_type->m_abi == ASR::abiType::BindC ||
             iface_type->m_abi == ASR::abiType::BindJS ||
             iface_type->m_abi == ASR::abiType::BindPython)) {
            func_type->m_abi = iface_type->m_abi;
        } else {
            func_type->m_abi = ASR::abiType::Source;
        }
        func_type->m_deftype = ASR::deftypeType::Implementation;
        parent_scope->add_or_overwrite_symbol(to_lower(x.m_name), ASR::down_cast<ASR::symbol_t>(tmp));
        current_scope = parent_scope;
        if (compiler_options.implicit_typing) {
            implicit_mapping[get_hash(tmp)] = implicit_dictionary;
            implicit_dictionary.clear();
        }
    }

    // The part of `item`, in the specification part of a templated
    // subprogram whose deferred arguments are `temp_args`, that declares
    // deferred constants or procedures (`deferred == true`), or the part that
    // declares anything else (`deferred == false`); nullptr if that part is empty.
    // Deferred constants and procedures belong to the Template of the subprogram,
    // like a `deferred type` statement, because instantiation only substitutes
    // the deferred arguments it finds there; everything else belongs to the
    // subprogram itself. An ordinary interface block is accepted for a
    // deferred argument too, as it is in a template
    // construct: its interface bodies named by a deferred argument declare
    // deferred procedures, and its other items (e.g. external procedures)
    // stay in the subprogram, so a block that mixes both is split.
    // An interface body named as the interface-name of a
    // `deferred procedure(...)` statement (`deferred_ifaces`) belongs to the
    // Template as well, so that the statement, visited there, sees it.
    static AST::decl_stmt_t *deferred_argument_part(Allocator &al,
            AST::decl_stmt_t *item, char **temp_args, size_t n_temp_args,
            const std::set<std::string> &deferred_ifaces, bool deferred) {
        if (AST::is_a<AST::Declaration_t>(*item)
                && is_deferred_const_decl(
                    *AST::down_cast<AST::Declaration_t>(item))) {
            return deferred ? item : nullptr;
        }
        if (AST::is_a<AST::DeferredProcedure_t>(*item)) {
            return deferred ? item : nullptr;
        }
        if (!AST::is_a<AST::Interface_t>(*item)) {
            return deferred ? nullptr : item;
        }
        AST::Interface_t &iface = *AST::down_cast<AST::Interface_t>(item);
        if (AST::is_a<AST::DeferredInterfaceHeader_t>(*iface.m_header)) {
            return deferred ? item : nullptr;
        }
        bool is_abstract = AST::is_a<AST::AbstractInterfaceHeader_t>(
            *iface.m_header);
        if (!is_abstract && !AST::is_a<AST::InterfaceHeader_t>(*iface.m_header)) {
            return deferred ? nullptr : item;
        }
        Vec<AST::interface_item_t*> selected;
        selected.reserve(al, iface.n_items);
        for (size_t i = 0; i < iface.n_items; i++) {
            bool is_deferred = false;
            if (AST::is_a<AST::InterfaceProc_t>(*iface.m_items[i])) {
                AST::program_unit_t *proc = AST::down_cast<AST::InterfaceProc_t>(
                    iface.m_items[i])->m_proc;
                char *name = nullptr;
                if (AST::is_a<AST::Subroutine_t>(*proc)) {
                    name = AST::down_cast<AST::Subroutine_t>(proc)->m_name;
                } else if (AST::is_a<AST::Function_t>(*proc)) {
                    name = AST::down_cast<AST::Function_t>(proc)->m_name;
                }
                for (size_t j = 0; name && !is_abstract && j < n_temp_args;
                        j++) {
                    if (to_lower(name) == to_lower(temp_args[j])) {
                        is_deferred = true;
                        break;
                    }
                }
                if (name && deferred_ifaces.count(to_lower(name)) > 0) {
                    is_deferred = true;
                }
            }
            if (is_deferred == deferred) selected.push_back(al, iface.m_items[i]);
        }
        if (selected.size() == 0) return nullptr;
        if (selected.size() == iface.n_items) return item;
        return AST::down_cast<AST::decl_stmt_t>(AST::make_Interface_t(al,
            iface.base.base.loc, iface.m_header, iface.m_trivia,
            selected.p, selected.size()));
    }

    // The interface-names of the `deferred procedure(...)` statements in
    // `items`.
    static std::set<std::string> deferred_procedure_interfaces(
            AST::decl_stmt_t **items, size_t n_items) {
        std::set<std::string> names;
        for (size_t i = 0; i < n_items; i++) {
            if (AST::is_a<AST::DeferredProcedure_t>(*items[i])) {
                names.insert(to_lower(AST::down_cast<AST::DeferredProcedure_t>(
                    items[i])->m_interface_name));
            }
        }
        return names;
    }

    static std::string deferred_const_spelling_msg(const std::string &name) {
        return "'" + name + "' is a deferred argument of the template, so a"
            " type declaration of it declares a deferred constant, which is"
            " spelled `deferred <type>, parameter :: " + name + "`";
    }

    // The entity `name` of a type declaration (not a procedure declaration)
    // in `items`, or nullptr if there is none.
    static const AST::var_sym_t *find_type_declaration(
            AST::decl_stmt_t **items, size_t n_items, const std::string &name) {
        for (size_t i = 0; i < n_items; i++) {
            if (!AST::is_a<AST::Declaration_t>(*items[i])) continue;
            const AST::Declaration_t &decl =
                *AST::down_cast<AST::Declaration_t>(items[i]);
            if (decl.m_vartype == nullptr) continue;
            if (AST::is_a<AST::AttrType_t>(*decl.m_vartype)
                    && AST::down_cast<AST::AttrType_t>(decl.m_vartype)->m_type
                        == AST::decl_typeType::TypeProcedure) continue;
            for (size_t j = 0; j < decl.n_syms; j++) {
                if (decl.m_syms[j].m_name
                        && to_lower(decl.m_syms[j].m_name) == name) {
                    return &decl.m_syms[j];
                }
            }
        }
        return nullptr;
    }

    void check_templated_subprogram_args(SymbolTable *scope,
            const std::vector<std::string> &args, AST::decl_stmt_t **items,
            size_t n_items, const std::string &kind, const Location &loc) {
        // Deferred declarations belong to the Template, not to the child
        // procedure or a host scope.
        bool undeclared = false;
        for (const std::string &arg: args) {
            if (scope->get_symbol(arg)) continue;
            undeclared = true;
            // A type declaration such as `integer :: n` or
            // `integer, parameter :: n = 7` declared an ordinary local of the
            // subprogram, which keeps its uses in the body resolved, so this
            // is the only error reported for it.
            if (const AST::var_sym_t *sym = find_type_declaration(items,
                    n_items, arg)) {
                diag.add(diag::Diagnostic(deferred_const_spelling_msg(arg),
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {sym->loc})}));
            } else {
                diag.add(diag::Diagnostic(
                    "template argument '" + arg + "' has not been declared in "
                    "templated " + kind + " specification",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {loc})}));
            }
        }
        if (undeclared) throw SemanticAbort();
    }

    void visit_Subroutine(const AST::Subroutine_t &x) {
        ProcedureScopeRecovery procedure_scope_recovery(*this);
        DeclaredUnitName declared_unit_name(declared_unit_names, x.m_name);
        IgnoreTkrScope ignore_tkr_scope(*this, true);
        // Restored on exit: a subroutine nested in a template (e.g. a deferred
        // interface body) must not end the enclosing template's context.
        bool is_template_copy = is_template;
        in_Subroutine = true;
        SetChar current_function_dependencies_copy = current_function_dependencies;
        current_function_dependencies.clear(al);
        simd_variables.clear();
        ASR::accessType s_access = dflt_access;
        ASR::deftypeType deftype = ASR::deftypeType::Implementation;
        std::string sym_name = to_lower(x.m_name);

        SymbolTable *grandparent_scope = current_scope;
        ScopingUnitScope scoping_unit_scope(*this, ScopingUnitKind::Other);
        PendingAttributeScope pending_attribute_scope(*this, x.m_items, x.n_items);
        ImplicitNoneScope implicit_none_scope(*this, x.m_items, x.n_items);
        SymbolTable *parent_scope = current_scope;
        current_scope = al.make_new<SymbolTable>(parent_scope);
        ClassProcedureScope class_procedure_scope(*this);
        GenericClassProcedureScope generic_class_procedure_scope(*this);
        // The braces of a templated subprogram hold its deferred arguments;
        // an ordinary subprogram has none, and must not inherit the list of a
        // host template (C1613).
        std::vector<std::string> subroutine_temp_args;
        for (size_t i=0; i<x.n_temp_args; i++) {
            subroutine_temp_args.push_back(to_lower(x.m_temp_args[i]));
        }
        DeferredArgScope deferred_arg_scope(*this, sym_name, subroutine_temp_args,
            x.n_temp_args > 0);
        TemplateDefinitionScope template_definition_scope(*this, x.n_temp_args > 0);

        // Handle templated subroutines
        std::vector<std::string> saved_explicit_intrinsic_procedures = explicit_intrinsic_procedures;
        explicit_intrinsic_procedures.clear();
        // Save the externals accumulated by the enclosing scope so they are
        // restored (not discarded) once this subroutine has been processed.
        // A contained subroutine must not wipe the host scope's external
        // procedures; otherwise a later reference in the host (e.g. a typed
        // external function call in a program that also has a CONTAINS section)
        // would wrongly be seen as having no interface.
        std::vector<std::string> saved_external_procedures = external_procedures;
        // Pending `optional` statements apply only to the scoping unit in
        // which they appear: start empty and restore the host's entries once
        // this procedure (possibly an interface body) has been processed.
        std::map<std::string, ASR::presenceType> saved_assgnd_presence = assgnd_presence;
        assgnd_presence.clear();
        std::set<std::string> deferred_ifaces = deferred_procedure_interfaces(
            x.m_items, x.n_items);
        if (x.n_temp_args > 0) {
            is_template = true;

            SetChar temp_args;
            temp_args.reserve(al, x.n_temp_args);
            for (size_t i=0; i < x.n_temp_args; i++) {
                current_procedure_args.push_back(to_lower(x.m_temp_args[i]));
                temp_args.push_back(al, s2c(al, to_lower(x.m_temp_args[i])));
            }

            Vec<ASR::require_instantiation_t*> reqs;
            reqs.reserve(al, x.n_items);
            for (size_t i=0; i<x.n_items; i++) {
                if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
                if (AST::is_a<AST::Require_t>(*x.m_items[i])) {
                    AST::Require_t *r = AST::down_cast<AST::Require_t>(x.m_items[i]);
                    for (size_t i=0; i<r->n_reqs; i++) {
                        visit_unit_require(*r->m_reqs[i]);
                        reqs.push_back(al, ASR::down_cast<ASR::require_instantiation_t>(tmp));
                        tmp = nullptr;
                    }
                }

                if (AST::is_a<AST::DerivedType_t>(*x.m_items[i])) {
                    AST::DerivedType_t *dt = AST::down_cast<AST::DerivedType_t>(x.m_items[i]);
                    if (std::find(current_procedure_args.begin(),
                                  current_procedure_args.end(),
                                  to_lower(dt->m_name)) != current_procedure_args.end()) {
                        visit_decl_stmt(*x.m_items[i]);
                    }
                }

                // Deferred constants and procedures belong to the Template,
                // exactly like a `deferred type` statement.
                if (AST::decl_stmt_t *deferred_part = deferred_argument_part(
                        al, x.m_items[i], x.m_temp_args, x.n_temp_args,
                        deferred_ifaces, true)) {
                    visit_decl_stmt(*deferred_part);
                }
            }

            ASR::asr_t *temp = ASR::make_Template_t(al, x.base.base.loc,
                current_scope, s2c(al, sym_name), temp_args.p, temp_args.size(), reqs.p, reqs.size());

            parent_scope->add_symbol(sym_name, ASR::down_cast<ASR::symbol_t>(temp));
            parent_scope = current_scope;
            current_scope = al.make_new<SymbolTable>(parent_scope);
            current_procedure_args.clear();
        }

        record_procedure_references(current_scope, x.m_items, x.n_items);
        ContainedProcedureScope contained_procedures(*this, x.m_contains, x.n_contains);
        EntryArgsScope entry_args(*this, x.m_items, x.n_items);
        bool subroutine_has_alternate_returns = false;
        for (size_t i=0; i<x.n_args; i++) {
            char *arg=x.m_args[i].m_arg;
            if (arg) {
                current_procedure_args.push_back(to_lower(arg));
            } else {
                subroutine_has_alternate_returns = true;
            }
        }
        if (subroutine_has_alternate_returns) {
            current_procedure_args.push_back("__lfortran_alt_ret");
        }
        std::string current_procedure_result_copy = current_procedure_result;
        SymbolTable *current_procedure_result_scope_copy = current_procedure_result_scope;
        current_procedure_result.clear();
        current_procedure_result_scope = nullptr;
        // Restored on exit: the enclosing procedure (the host of an internal
        // procedure or of an interface body) keeps its own ABI.
        ASR::abiType current_procedure_abi_type_copy = current_procedure_abi_type;
        current_procedure_abi_type = ASR::abiType::Source;
        char *bindc_name=nullptr;
        extract_bind(x, current_procedure_abi_type, bindc_name, diag, *this);

        // iterate over declarations and check if global save is present
        bool is_global_save_enabled_copy = is_global_save_enabled;
        std::set<std::string> explicit_save_symbols_copy = explicit_save_symbols;
        check_if_global_save_is_enabled( x );
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Use)) continue;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        check_single_implicit_none(x);
        if (compiler_options.implicit_typing) {
            Location a_loc = x.base.base.loc;
            populate_implicit_dictionary(a_loc, implicit_dictionary);
            process_implicit_statements(x, implicit_dictionary);
        } else {
            for (size_t i=0; i<x.n_items; i++) {
                if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Implicit)) continue;
                if (!AST::is_a<AST::ImplicitNone_t>(*x.m_items[i])) {
                    diag.add(diag::Diagnostic(
                        "Implicit typing is not allowed, enable it by using --implicit-typing ",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.m_items[i]->base.loc})}));
                    throw SemanticAbort();
                }
            }
        }
        Vec<size_t> procedure_decl_indices; procedure_decl_indices.reserve(al, 0);
        Vec<AST::decl_stmt_t*> later_interface_decls; later_interface_decls.reserve(al, 0);
        // The COMMON statements below are visited only after the other
        // declarations, so what they place in a common block is collected
        // here, while an array bound or a character length of this
        // specification part may still name one of those objects.
        CommonBlockObjectsScope common_block_objects(*this, x.m_items, x.n_items);
        for (size_t i=0; i<x.n_items; i++) {
            if (AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Statement)) {
                if (!AST::is_a<AST::Format_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::Entry_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::DataStmt_t>(*x.m_items[i])) {
                    seen_executable_stmt_for_ignore_tkr = true;
                }
                continue;
            }
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (is_equivalence_declaration(x.m_items[i])) continue;
            if (is_common_declaration(x.m_items[i])) continue;
            // The deferred constants and procedures belong to the Template,
            // where they were declared above; declaring them here as well would
            // shadow them with a symbol that instantiation never substitutes.
            AST::decl_stmt_t *item = x.m_items[i];
            if (x.n_temp_args > 0) {
                item = deferred_argument_part(al, item, x.m_temp_args,
                    x.n_temp_args, deferred_ifaces, false);
                if (!item) continue;
            }
            is_Function = true;
            if(x.m_items[i]->type == AST::decl_stmtType::Declaration) {
                AST::Declaration_t decl = (const AST::Declaration_t &)*x.m_items[i];
                if(decl.m_vartype &&
                        !AST::is_a<AST::AttrTraitClass_t>(*decl.m_vartype)) {
                    AST::AttrType_t* type = nullptr;
                    if (AST::is_a<AST::AttrType_t>(*decl.m_vartype)) {
                        type = AST::down_cast<AST::AttrType_t>(decl.m_vartype);
                    } else if  (AST::is_a<AST::AttrTypeList_t>(*decl.m_vartype)){
                        type = AST::down_cast<AST::AttrType_t>(
                                AST::down_cast<AST::decl_attribute_t>(
                                    AST::make_AttrType_t(
                                    al, decl.m_vartype->base.loc, 
                                    AST::decl_typeType::TypeType,
                                    nullptr, 0, decl.m_vartype, 
                                    nullptr, AST::symbolType::None)));
                        
                    } 

                    LCOMPILERS_ASSERT(type);

                    if(type && type->m_type == AST::decl_typeType::TypeProcedure &&
                           type->m_name && to_lower(type->m_name) == sym_name) {
                        check_self_dependent_interface(decl, sym_name);
                        procedure_decl_indices.push_back(al, i);
                        continue;
                    }
                }
            }
            if (has_interface_declared_later(x.m_items, i, x.n_items,
                    &contained_procedures)) {
                later_interface_decls.push_back(al, item);
                is_Function = false;
                continue;
            }
            if (!AST::is_a<AST::Require_t>(*x.m_items[i])) {
                try {
                    visit_decl_stmt(*item);
                } catch (SemanticAbort &e) {
                    if ( !compiler_options.continue_compilation ) throw e;
                }
            }
            is_Function = false;
        }
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!is_common_declaration(x.m_items[i])) continue;
            is_Function = true;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
            is_Function = false;
        }
        complete_common_blocks(x.m_items, x.n_items);
        report_untyped_attribute_symbols();
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!is_equivalence_declaration(x.m_items[i])) continue;
            is_Function = true;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
            is_Function = false;
        }
        process_simd_variables();
        // The internal procedures start from this procedure's implicit
        // typing rules (F2018 8.7 p4).
        if (compiler_options.implicit_typing) {
            implicit_stack.push_back(implicit_dictionary);
        }
        for (size_t i=0; i<x.n_contains; i++) {
            bool current_storage_save = default_storage_save;
            default_storage_save = false;
            std::map<std::string, ASR::ttype_t*> implicit_dictionary_copy = implicit_dictionary;
            std::vector<std::string> current_procedure_args_copy = current_procedure_args;
            current_procedure_args.clear();
            SymbolTable *host_scope = current_scope;
            try {
                visit_program_unit(*x.m_contains[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
                // An abort in the declarations of a procedure leaves its scope
                // current.
                current_scope = host_scope;
            }
            implicit_dictionary = implicit_dictionary_copy;
            current_procedure_args = current_procedure_args_copy;
            default_storage_save = current_storage_save;
        }
        if (compiler_options.implicit_typing) {
            implicit_stack.pop_back();
        }
        visit_later_interface_decls(later_interface_decls);
        Vec<ASR::expr_t*> args;
        args.reserve(al, x.n_args);
        bool has_alternate_returns = false;
        for (size_t i=0; i<x.n_args; i++) {
            char *arg=x.m_args[i].m_arg;
            if (!arg) {
                has_alternate_returns = true;
                continue;
            }
            std::string arg_s = to_lower(arg);
            if (current_scope->get_symbol(arg_s) == nullptr) {
                if (!declare_undeclared_dummy_arg(arg_s, x.base.base.loc,
                        current_scope->counter, true)) {
                    continue;
                }
            }
            ASR::symbol_t *var = current_scope->get_symbol(arg_s);
            if (current_procedure_abi_type == ASR::abiType::BindC && ASR::is_a<ASR::Variable_t>(*var)) {
                ASR::Variable_t *var_sym = ASR::down_cast<ASR::Variable_t>(var);
                if (var_sym->m_value_attr && var_sym->m_presence == ASR::presenceType::Optional) {
                    diag.add(diag::Diagnostic(
                        "Variable `" + arg_s + "` cannot have both the OPTIONAL and VALUE attribute"
                        " because procedure `" + std::string(x.m_name) + "` is BIND(C)",
                        diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {x.m_args[i].loc})}));
                    if (!compiler_options.continue_compilation){
                        throw SemanticAbort();
                    }
                }
            }
            args.push_back(al, ASRUtils::EXPR(ASR::make_Var_t(al, x.base.base.loc,
                var)));
        }
        validate_pending_contiguous();
        process_ignore_tkr_directives(current_procedure_abi_type);
        if (has_alternate_returns) {
            if (current_scope->get_symbol("__lfortran_alt_ret") == nullptr) {
                ASR::ttype_t* int_type = ASRUtils::TYPE(ASR::make_Integer_t(al, x.base.base.loc, compiler_options.po.default_integer_kind));
                ASR::symbol_t* alt_ret_sym = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(al,
                    x.base.base.loc, current_scope, s2c(al, "__lfortran_alt_ret"), nullptr, 0,
                    ASR::intentType::Out, nullptr, nullptr, ASR::storage_typeType::Default,
                    int_type, nullptr, ASR::abiType::Source, ASR::accessType::Public, ASR::presenceType::Required,
                    false));
                current_scope->add_symbol("__lfortran_alt_ret", alt_ret_sym);
            }
            ASR::symbol_t *alt_var = current_scope->get_symbol("__lfortran_alt_ret");
            args.push_back(al, ASRUtils::EXPR(ASR::make_Var_t(al, x.base.base.loc, alt_var)));
        }
        if (assgnd_access.count(sym_name)) {
            s_access = assgnd_access[sym_name];
        }
        if (is_interface){
            deftype = ASR::deftypeType::Interface;
        }
        bool is_pure = false, is_module = false, is_elemental = false;
        bool is_impure = false;
        for( size_t i = 0; i < x.n_attributes; i++ ) {
            switch( x.m_attributes[i]->type ) {
                case AST::decl_attributeType::SimpleAttribute: {
                    AST::SimpleAttribute_t* simple_attr = AST::down_cast<AST::SimpleAttribute_t>(x.m_attributes[i]);
                    if( simple_attr->m_attr == AST::simple_attributeType::AttrPure ) {
                        is_pure = true;
                    } else if( simple_attr->m_attr == AST::simple_attributeType::AttrImpure ) {
                        is_impure = true;
                    } else if( simple_attr->m_attr == AST::simple_attributeType::AttrModule ) {
                        is_module = true;
                    } else if( simple_attr->m_attr == AST::simple_attributeType::AttrElemental ) {
                        is_elemental = true;
                    }
                    break;
                }
                default: {
                    // Continue with the original behaviour
                    // of not processing unrequired attributes
                    break;
                }
            }
        }
        // F2018 15.8.1: an elemental procedure without the IMPURE prefix is
        // pure.
        if( is_elemental && !is_impure ) {
            is_pure = true;
        }

        bool update_gp = false;
        int gp_index_to_be_updated = -1;
        ASR::symbol_t* f1_ = nullptr;
        if (parent_scope->get_symbol(sym_name) != nullptr
                && !is_forward_instantiation_procedure(parent_scope->get_symbol(sym_name))) {
            f1_ = parent_scope->get_symbol(sym_name);
            ASR::symbol_t *f1 = ASRUtils::symbol_get_past_external(f1_);
            if (ASR::is_a<ASR::Function_t>(*f1)) {
                ASR::Function_t* f2 = ASR::down_cast<ASR::Function_t>(f1);
                if (ASRUtils::get_FunctionType(f2)->m_abi == ASR::abiType::ExternalUndefined ||
                    ASRUtils::get_FunctionType(f2)->m_deftype == ASR::deftypeType::Interface) {
                    bool is_placeholder = (f2->n_args == 0 && f2->m_return_var == nullptr);
                    bool was_module_procedure = ASRUtils::get_FunctionType(f2)->m_module;

                    if (!is_placeholder && !was_module_procedure && !in_submodule && deftype != ASR::deftypeType::Interface) {
                        std::vector<Location> locs = {f1->base.loc};
                        std::vector<diag::Label> labels;
                        labels.push_back(diag::Label("", {x.base.base.loc}));
                        labels.push_back(diag::Label("is already defined here", locs, false));
                        diag.add(diag::Diagnostic(
                            "Procedure '" + sym_name + "' is already defined as an interface body",
                            diag::Level::Error, diag::Stage::Semantic, labels));
                        in_Subroutine = false;
                        throw SemanticAbort();
                    }
                    // Previous declaration will be shadowed
                    if (!consume_submodule_host_symbol(parent_scope, sym_name)) {
                        parent_scope->erase_symbol(sym_name);
                    }
                } else if (consume_submodule_host_symbol(parent_scope, sym_name)) {
                    // Per F2018 19.5.1.4, a local procedure in a submodule
                    // shadows a host-associated procedure from its parent.
                } else {
                    diag.add(diag::Diagnostic(
                        "Subroutine already defined " + sym_name,
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.base.base.loc})}));
                    throw SemanticAbort();
                }
            } else if( ASR::is_a<ASR::GenericProcedure_t>(*f1) ) {
                ASR::GenericProcedure_t* gp = ASR::down_cast<ASR::GenericProcedure_t>(f1);
                if( sym_name == gp->m_name ) {
                    sym_name = sym_name + "~genericprocedure";
                }

                if( !ASR::is_a<ASR::GenericProcedure_t>(*f1_) ) {
                    update_gp = true;
                    Vec<ASR::symbol_t*> gp_procs;
                    gp_procs.from_pointer_n_copy(al, gp->m_procs, gp->n_procs);
                    f1_ = ASR::down_cast<ASR::symbol_t>(ASR::make_GenericProcedure_t(al, f1->base.loc,
                        parent_scope, gp->m_name, gp_procs.p, gp_procs.size(), gp->m_access));
                    parent_scope->overwrite_symbol(gp->m_name, f1_);
                }

                for( size_t igp = 0; igp < gp->n_procs; igp++ ) {
                    if( std::string(ASRUtils::symbol_name(gp->m_procs[igp])) == sym_name ) {
                        gp_index_to_be_updated = static_cast<int>(igp);
                        break;
                    }
                }

                // Any import from parent module will be shadowed
                if (!in_submodule) {
                    parent_scope->erase_symbol(sym_name);
                }
            } else if (compiler_options.implicit_typing && ASR::is_a<ASR::Variable_t>(*f1)) {
                // function previously added as variable due to implicit typing
                parent_scope->erase_symbol(sym_name);
            } else if (consume_submodule_host_symbol(parent_scope, sym_name)) {
                // Per F2018 19.5.1.4, a local procedure in a submodule
                // shadows a host-associated entity from its parent.
            } else {
                diag.add(diag::Diagnostic(
                    "Subroutine already defined " + sym_name,
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.base.base.loc})}));
                throw SemanticAbort();
            }
        }
        ASR::symbol_t* existing_sym_check = parent_scope->resolve_symbol(sym_name);
        if (existing_sym_check) {
            existing_sym_check = ASRUtils::symbol_get_past_external(existing_sym_check);
        }
        if ( interface_name == sym_name || is_pending_generic_procedure(sym_name, parent_scope, false) ||
             (existing_sym_check && ASR::is_a<ASR::GenericProcedure_t>(*existing_sym_check)) ) {
            sym_name = sym_name + "~genericprocedure";
        }

        // Check for function/subroutine attribute conflict
        ASR::symbol_t* existing_sym = parent_scope->get_symbol(sym_name);
        if (existing_sym != nullptr && !is_forward_instantiation_procedure(existing_sym)) {
            ASR::symbol_t* existing_past_ext = ASRUtils::symbol_get_past_external(existing_sym);
            if (ASR::is_a<ASR::Function_t>(*existing_past_ext)) {
                ASR::Function_t* existing_func = ASR::down_cast<ASR::Function_t>(existing_past_ext);
                if (existing_func->m_return_var != nullptr) {
                    std::string original_name = to_lower(std::string(x.m_name));
                    diag.add(diag::Diagnostic(
                        "`function` attribute of '" + original_name +
                        "' conflicts with `subroutine` attribute",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("declared as subroutine here", {x.base.base.loc}),
                            diag::Label("previously declared as function here",
                                        {existing_past_ext->base.loc}, false)
                        }));
                    if (!compiler_options.continue_compilation) {
                        in_Subroutine = false;
                        throw SemanticAbort();
                    }
                    // In continue mode, keep going after recording the diagnostic.
                    parent_scope->erase_symbol(sym_name);
                }
            }
        }

        SetChar func_deps;
        func_deps.reserve(al, current_function_dependencies.size());
        for( auto& itr: current_function_dependencies ) {
            func_deps.push_back(al, s2c(al, itr));
        }
        bool init_deterministic = (deftype == ASR::deftypeType::Implementation);
        bool init_side_effect_free = (deftype == ASR::deftypeType::Implementation)
                                     || is_pure || is_elemental;
        tmp = ASRUtils::make_Function_t_util(
            al, x.base.base.loc,
            /* a_symtab */ current_scope,
            /* a_name */ s2c(al, to_lower(sym_name)),
            func_deps.p, func_deps.size(),
            /* a_args */ args.p,
            /* n_args */ args.size(),
            /* a_body */ nullptr,
            /* n_body */ 0,
            nullptr,
            current_procedure_abi_type,
            s_access, deftype, bindc_name,
            is_elemental, is_pure, is_module, false, false,
            nullptr, 0,
            is_requirement, init_deterministic, init_side_effect_free,
            /* m_c_header */ nullptr,
            // The name locations are metadata for tooling and diagnostics.
            // Only the modes that keep array-by-data descriptor originals
            // (`--separate-compilation`, and each interactive cell) need
            // them to tell user-written procedures from generated helpers;
            // leaving them unset elsewhere keeps ordinary output unchanged.
            /* m_start_name */ (compiler_options.interactive
                || compiler_options.separate_compilation) && x.m_start_name
                ? x.m_start_name : nullptr,
            /* m_end_name */ (compiler_options.interactive
                || compiler_options.separate_compilation) && x.m_end_name
                ? x.m_end_name : nullptr);
        PureChecks::check_declaration(
            *ASR::down_cast<ASR::Function_t>(ASR::down_cast<ASR::symbol_t>(tmp)),
            to_lower(x.m_name), diag, compiler_options);
        ElementalChecks::check_procedure(
            *ASR::down_cast<ASR::Function_t>(ASR::down_cast<ASR::symbol_t>(tmp)),
            to_lower(x.m_name), diag, compiler_options);
        tmp = complete_instantiation_procedure(tmp, parent_scope, x.base);
        handle_save();
        procedure_scope_recovery.checking_traits = true;
        check_runtime_trait_dummies(*ASR::down_cast2<ASR::Function_t>(tmp));
        check_runtime_trait_locals();
        procedure_scope_recovery.checking_traits = false;
        resolve_omp_threadprivate_vars(x.m_items, x.n_items);
        parent_scope->add_or_overwrite_symbol(sym_name, ASR::down_cast<ASR::symbol_t>(tmp));

        // Self referencing procedure declarations
        for (size_t i : procedure_decl_indices) {
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        if( update_gp ) {
            LCOMPILERS_ASSERT(gp_index_to_be_updated >= 0);
            ASR::GenericProcedure_t* f1_gp = ASR::down_cast<ASR::GenericProcedure_t>(f1_);
            f1_gp->m_procs[gp_index_to_be_updated] = ASR::down_cast<ASR::symbol_t>(tmp);
        }
        // populate the external_procedures_mapping
        uint64_t hash = get_hash(tmp);
        external_procedures_mapping[hash] = external_procedures;
        external_procedures = saved_external_procedures;
        explicit_intrinsic_procedures_mapping[hash] = explicit_intrinsic_procedures;
        explicit_intrinsic_procedures = saved_explicit_intrinsic_procedures;
        assgnd_presence = saved_assgnd_presence;
        if (subroutine_contains_entry_function(sym_name, x.m_items, x.n_items)) {
            /*
                This subroutine contains an entry function, create
                template function for each entry and a master function
            */
            for (auto &entry_function: entry_functions[sym_name]) {
                create_template_entry_function(x.base.base.loc, entry_function.first, entry_function_args[entry_function.first]);
            }
            std::vector<AST::arg_t> master_args = perform_argument_mapping(x, sym_name);

            create_template_entry_function(x.base.base.loc, sym_name+"_main__lcompilers", master_args, true);
            remove_unused_assumed_length_locals(current_scope);
            clear_non_dummy_ignore_tkr(current_scope);
        }
        entry_function_args.clear();
        try {
            add_class_procedures();
            set_aside_procedure_generic_class_procedures();
            // An external procedure is a program unit.
            if (grandparent_scope->parent == nullptr) {
                add_procedure_generic_class_procedures();
            }
        } catch (SemanticAbort &e) {
            if ( !compiler_options.continue_compilation ) throw e;
        }
        if (x.n_temp_args > 0) {
            current_scope = grandparent_scope;
        } else {
            current_scope = parent_scope;
        }
        /* FIXME: This can become incorrect/get cleared prematurely, perhaps
           in nested functions, and also in callback.f90 test, but it may not
           matter since we would have already checked the intent */
        current_procedure_args.clear();
        current_procedure_result = current_procedure_result_copy;
        current_procedure_result_scope = current_procedure_result_scope_copy;
        current_procedure_abi_type = current_procedure_abi_type_copy;

        // print_implicit_dictionary(implicit_dictionary);
        // get hash of the function and add it to the implicit_mapping
        if (compiler_options.implicit_typing) {
            uint64_t hash = get_hash(tmp);

            implicit_mapping[hash] = implicit_dictionary;

            implicit_dictionary.clear();
        }

        current_function_dependencies = current_function_dependencies_copy;
        in_Subroutine = false;
        is_template = is_template_copy;
        is_global_save_enabled = is_global_save_enabled_copy;
        explicit_save_symbols = explicit_save_symbols_copy;
        // A templated subroutine is complete; `parent_scope` is the Template
        // built for it. Checked last, once the enclosing context has been
        // restored, so that an abort here leaves the visitor in the same state
        // as a clean return.
        if (x.n_temp_args > 0) {
            check_templated_subprogram_args(parent_scope, subroutine_temp_args,
                x.m_items, x.n_items, "subroutine", x.base.base.loc);
            check_no_save_in_template(parent_scope);
        }
    }

    AST::AttrType_t* find_return_type(AST::decl_attribute_t** attributes,
            size_t n, const Location &loc, std::string &return_var_name, ASR::symbol_t* return_var_sym) {
        AST::AttrType_t* r = nullptr;
        bool found = false;
        bool are_all_attributes_simple = true;
        for (size_t i=0; i < n; i++) {
            if (!ASR::is_a<AST::SimpleAttribute_t>(*attributes[i])) {
                are_all_attributes_simple = false;
                break;
            }
        }
        if ((n == 0 || are_all_attributes_simple) && compiler_options.implicit_typing && !return_var_sym) {
            std::string first_letter = to_lower(std::string(1,return_var_name[0]));
            ASR::ttype_t* t = implicit_dictionary[first_letter];
            AST::decl_typeType ttype;
            if (t == nullptr) {
                diag.add(diag::Diagnostic(
                    "No implicit return type available for `" + return_var_name +"`",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {loc})}));
                throw SemanticAbort();
            }
            switch( t->type ) {
                case ASR::ttypeType::Integer: {
                    ttype = AST::decl_typeType::TypeInteger;
                    break;
                }
                case ASR::ttypeType::Real: {
                    // check if it is a double precision
                    int64_t a_kind = ASR::down_cast<ASR::Real_t>(t)->m_kind;
                    if (a_kind == 8) {
                        ttype = AST::decl_typeType::TypeDoublePrecision;
                        break;
                    } else {
                        ttype = AST::decl_typeType::TypeReal;
                        break;
                    }
                }
                case ASR::ttypeType::Complex: {
                    ttype = AST::decl_typeType::TypeComplex;
                    break;
                }
                case ASR::ttypeType::Logical: {
                    ttype = AST::decl_typeType::TypeLogical;
                    break;
                }
                case ASR::ttypeType::String: {
                    ttype = AST::decl_typeType::TypeCharacter;
                    break;
                }
                default: {
                    diag.add(diag::Diagnostic(
                        "Implicit return type not supported yet",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {loc})}));
                    throw SemanticAbort();
                }
            }
            AST::ast_t* r_ast = AST::make_AttrType_t(al, loc, ttype, nullptr, 0, nullptr, nullptr, AST::symbolType::None);
            AST::decl_attribute_t* r_attr = AST::down_cast<AST::decl_attribute_t>(r_ast);
            r = AST::down_cast<AST::AttrType_t>(r_attr);
        }
        for (size_t i=0; i<n; i++) {
            if (AST::is_a<AST::AttrType_t>(*attributes[i]) ||
                    AST::is_a<AST::AttrTraitClass_t>(*attributes[i])) {
                if (found) {
                    diag.add(diag::Diagnostic(
                        "Return type declared twice",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {loc})}));
                    throw SemanticAbort();
                } else {
                    r = AST::is_a<AST::AttrTraitClass_t>(*attributes[i])
                        ? AST::down_cast2<AST::AttrType_t>(AST::make_AttrType_t(al,
                            attributes[i]->base.loc, AST::decl_typeType::TypeType,
                            nullptr, 0, attributes[i], nullptr, AST::symbolType::None))
                        : AST::down_cast<AST::AttrType_t>(attributes[i]);
                    found = true;
                }
            }
        }
        return r;
    }

    void visit_Function(const AST::Function_t &x) {
        ProcedureScopeRecovery procedure_scope_recovery(*this);
        DeclaredUnitName declared_unit_name(declared_unit_names, x.m_name);
        IgnoreTkrScope ignore_tkr_scope(*this, true);
        // Restored on exit, as in visit_Subroutine, so that a templated
        // function does not leave the template context set for the program
        // units that follow it.
        bool is_template_copy = is_template;
        in_Subroutine = true;
        SetChar current_function_dependencies_copy = current_function_dependencies;
        current_function_dependencies.clear(al);
        simd_variables.clear();
        // Extract local (including dummy) variables first
        current_symbol = (int64_t) ASR::symbolType::Function;
        ASR::accessType s_access = dflt_access;
        ASR::deftypeType deftype = ASR::deftypeType::Implementation;
        std::string sym_name = to_lower(x.m_name);

        SymbolTable *grandparent_scope = current_scope;
        ScopingUnitScope scoping_unit_scope(*this, ScopingUnitKind::Other);
        PendingAttributeScope pending_attribute_scope(*this, x.m_items, x.n_items);
        ImplicitNoneScope implicit_none_scope(*this, x.m_items, x.n_items);
        SymbolTable *parent_scope = current_scope;
        current_scope = al.make_new<SymbolTable>(parent_scope);
        ClassProcedureScope class_procedure_scope(*this);
        GenericClassProcedureScope generic_class_procedure_scope(*this);
        // The braces of a templated subprogram hold its deferred arguments;
        // an ordinary subprogram has none, and must not inherit the list of a
        // host template (C1613).
        std::vector<std::string> function_temp_args;
        for (size_t i=0; i<x.n_temp_args; i++) {
            function_temp_args.push_back(to_lower(x.m_temp_args[i]));
        }
        DeferredArgScope deferred_arg_scope(*this, sym_name, function_temp_args,
            x.n_temp_args > 0);
        TemplateDefinitionScope template_definition_scope(*this, x.n_temp_args > 0);

        // Handle templated functions
        std::vector<std::string> saved_explicit_intrinsic_procedures = explicit_intrinsic_procedures;
        explicit_intrinsic_procedures.clear();
        // Save the externals accumulated by the enclosing scope so they are
        // restored (not discarded) once this function has been processed.
        // Without this, a bare `external foo` declared inside this function
        // would leak into a sibling program unit processed afterwards and
        // wrongly mark a later same-named declaration there as an external
        // procedure (dropping its explicitly declared type). This mirrors the
        // handling in visit_Subroutine.
        std::vector<std::string> saved_external_procedures = external_procedures;
        // Pending `optional` statements apply only to the scoping unit in
        // which they appear: start empty and restore the host's entries once
        // this procedure (possibly an interface body) has been processed.
        std::map<std::string, ASR::presenceType> saved_assgnd_presence = assgnd_presence;
        assgnd_presence.clear();
        OperatorProcedureScope operator_procedure_scope(*this, x.n_temp_args > 0);
        std::set<std::string> deferred_ifaces = deferred_procedure_interfaces(
            x.m_items, x.n_items);

        if (x.n_temp_args > 0) {
            is_template = true;

            SetChar temp_args;
            temp_args.reserve(al, x.n_temp_args);
            for (size_t i=0; i < x.n_temp_args; i++) {
                current_procedure_args.push_back(to_lower(x.m_temp_args[i]));
                temp_args.push_back(al, s2c(al, to_lower(x.m_temp_args[i])));
            }

            Vec<ASR::require_instantiation_t*> reqs;
            reqs.reserve(al, x.n_items);
            for (size_t i=0; i<x.n_items; i++) {
                if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
                if (AST::is_a<AST::Require_t>(*x.m_items[i])) {
                    AST::Require_t *r = AST::down_cast<AST::Require_t>(x.m_items[i]);
                    for (size_t i=0; i<r->n_reqs; i++) {
                        visit_unit_require(*r->m_reqs[i]);
                        reqs.push_back(al, ASR::down_cast<ASR::require_instantiation_t>(tmp));
                        tmp = nullptr;
                    }
                }
                if (AST::is_a<AST::DerivedType_t>(*x.m_items[i])) {
                    AST::DerivedType_t *dt = AST::down_cast<AST::DerivedType_t>(x.m_items[i]);
                    if (std::find(current_procedure_args.begin(),
                                  current_procedure_args.end(),
                                  to_lower(dt->m_name)) != current_procedure_args.end()) {
                        visit_decl_stmt(*x.m_items[i]);
                    }
                }

                // Deferred constants and procedures belong to the Template,
                // exactly like a `deferred type` statement.
                if (AST::decl_stmt_t *deferred_part = deferred_argument_part(
                        al, x.m_items[i], x.m_temp_args, x.n_temp_args,
                        deferred_ifaces, true)) {
                    visit_decl_stmt(*deferred_part);
                }
            }

            ASR::asr_t *temp = ASR::make_Template_t(al, x.base.base.loc,
                current_scope, s2c(al, sym_name), temp_args.p, temp_args.size(), reqs.p, reqs.size());
            parent_scope->add_symbol(sym_name, ASR::down_cast<ASR::symbol_t>(temp));
            parent_scope = current_scope;
            current_scope = al.make_new<SymbolTable>(parent_scope);
            current_procedure_args.clear();
        }

        record_procedure_references(current_scope, x.m_items, x.n_items);
        ContainedProcedureScope contained_procedures(*this, x.m_contains, x.n_contains);
        EntryArgsScope entry_args(*this, x.m_items, x.n_items);
        for (size_t i=0; i<x.n_args; i++) {
            char *arg=x.m_args[i].m_arg;
            current_procedure_args.push_back(to_lower(arg));
        }
        std::string current_procedure_result_copy = current_procedure_result;
        SymbolTable *current_procedure_result_scope_copy = current_procedure_result_scope;
        current_procedure_result_scope = current_scope;
        if (x.m_return_var == nullptr) {
            current_procedure_result = sym_name;
        } else if (AST::is_a<AST::Name_t>(*x.m_return_var)) {
            current_procedure_result = to_lower(
                AST::down_cast<AST::Name_t>(x.m_return_var)->m_id);
        } else {
            current_procedure_result.clear();
        }

        // Determine the ABI (Source or BindC for now). Restored on exit: the
        // enclosing procedure (the host of an internal procedure or of an
        // interface body) keeps its own ABI.
        ASR::abiType current_procedure_abi_type_copy = current_procedure_abi_type;
        current_procedure_abi_type = ASR::abiType::Source;
        char *bindc_name=nullptr;
        extract_bind(x, current_procedure_abi_type, bindc_name, diag, *this);

        // iterate over declarations and check if global save is present
        bool is_global_save_enabled_copy = is_global_save_enabled;
        std::set<std::string> explicit_save_symbols_copy = explicit_save_symbols;
        check_if_global_save_is_enabled( x );
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Use)) continue;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        check_single_implicit_none(x);
        if (compiler_options.implicit_typing) {
            Location a_loc = x.base.base.loc;
            populate_implicit_dictionary(a_loc, implicit_dictionary);
            process_implicit_statements(x, implicit_dictionary);
        } else {
            for (size_t i=0; i<x.n_items; i++) {
                if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Implicit)) continue;
                if (!AST::is_a<AST::ImplicitNone_t>(*x.m_items[i])) {
                    diag.add(diag::Diagnostic(
                        "Implicit typing is not allowed, enable it by using --implicit-typing ",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.m_items[i]->base.loc})}));
                    throw SemanticAbort();
                }
            }
        }
        Vec<size_t> procedure_decl_indices; procedure_decl_indices.reserve(al, 0);
        Vec<AST::decl_stmt_t*> later_interface_decls; later_interface_decls.reserve(al, 0);
        // The COMMON statements below are visited only after the other
        // declarations, so what they place in a common block is collected
        // here, while an array bound or a character length of this
        // specification part may still name one of those objects.
        CommonBlockObjectsScope common_block_objects(*this, x.m_items, x.n_items);
        for (size_t i=0; i<x.n_items; i++) {
            if (AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Statement)) {
                if (!AST::is_a<AST::Format_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::Entry_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::DataStmt_t>(*x.m_items[i])) {
                    seen_executable_stmt_for_ignore_tkr = true;
                }
                continue;
            }
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (is_equivalence_declaration(x.m_items[i])) continue;
            if (is_common_declaration(x.m_items[i])) continue;
            // The deferred constants and procedures belong to the Template,
            // where they were declared above; declaring them here as well would
            // shadow them with a symbol that instantiation never substitutes.
            AST::decl_stmt_t *item = x.m_items[i];
            if (x.n_temp_args > 0) {
                item = deferred_argument_part(al, item, x.m_temp_args,
                    x.n_temp_args, deferred_ifaces, false);
                if (!item) continue;
            }
            is_Function = true;
            if(x.m_items[i]->type == AST::decl_stmtType::Declaration) {
                AST::Declaration_t decl = (const AST::Declaration_t &)*x.m_items[i];
                if(decl.m_vartype &&
                        !AST::is_a<AST::AttrTraitClass_t>(*decl.m_vartype)) {
                    AST::AttrType_t* type = nullptr;
                    if (AST::is_a<AST::AttrType_t>(*decl.m_vartype)) {
                        type = AST::down_cast<AST::AttrType_t>(decl.m_vartype);
                    } else if  (AST::is_a<AST::AttrTypeList_t>(*decl.m_vartype)){
                        type = AST::down_cast<AST::AttrType_t>(
                                AST::down_cast<AST::decl_attribute_t>(
                                    AST::make_AttrType_t(
                                    al, decl.m_vartype->base.loc, 
                                    AST::decl_typeType::TypeType,
                                    nullptr, 0, decl.m_vartype, 
                                    nullptr, AST::symbolType::None)));
                        
                    } 

                    LCOMPILERS_ASSERT(type);
                    if(type && type->m_type == AST::decl_typeType::TypeProcedure &&
                           type->m_name && to_lower(type->m_name) == sym_name) {
                        check_self_dependent_interface(decl, sym_name);
                        procedure_decl_indices.push_back(al, i);
                        continue;
                    }
                }
            }
            // The internal procedures are visited only after the dummy
            // arguments are complete, so here only a later interface body
            // can be waited for.
            if (has_interface_declared_later(x.m_items, i, x.n_items, nullptr)) {
                later_interface_decls.push_back(al, item);
                is_Function = false;
                continue;
            }
            if (!AST::is_a<AST::Require_t>(*x.m_items[i])) {
                try {
                    visit_decl_stmt(*item);
                } catch (SemanticAbort &e) {
                    if ( !compiler_options.continue_compilation ) throw e;
                }
            }
            is_Function = false;
        }
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!is_common_declaration(x.m_items[i])) continue;
            is_Function = true;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
            is_Function = false;
        }
        complete_common_blocks(x.m_items, x.n_items);
        {
            // A DIMENSION statement may name the function result, whose type
            // comes from the function prefix and is applied to it below.
            std::string result_name = to_lower(x.m_name);
            if (x.m_return_var && AST::is_a<AST::Name_t>(*x.m_return_var)) {
                result_name = to_lower(
                    AST::down_cast<AST::Name_t>(x.m_return_var)->m_id);
            }
            bool prefix_typed = false;
            for (size_t i = 0; i < x.n_attributes; i++) {
                if (AST::is_a<AST::AttrType_t>(*x.m_attributes[i])) {
                    prefix_typed = true;
                }
            }
            ASR::symbol_t *pending_result = nullptr;
            auto it = symbols_having_only_attributes_without_type.find(result_name);
            if (prefix_typed && it != symbols_having_only_attributes_without_type.end()) {
                pending_result = it->second;
                symbols_having_only_attributes_without_type.erase(it);
            }
            report_untyped_attribute_symbols();
            if (pending_result) {
                symbols_having_only_attributes_without_type[result_name] = pending_result;
            }
        }
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!is_equivalence_declaration(x.m_items[i])) continue;
            is_Function = true;
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
            is_Function = false;
        }
        visit_later_interface_decls(later_interface_decls);
        process_simd_variables();

        // Convert and check arguments
        Vec<ASR::expr_t*> args;
        args.reserve(al, x.n_args);
        for (size_t i=0; i<x.n_args; i++) {
            char *arg=x.m_args[i].m_arg;
            std::string arg_s = to_lower(arg);
            if (current_scope->get_symbol(arg_s) == nullptr) {
                declare_undeclared_dummy_arg(arg_s, x.base.base.loc,
                    current_scope->counter, false);
            }
            ASR::symbol_t *var = current_scope->get_symbol(arg_s);
            args.push_back(al, ASRUtils::EXPR(ASR::make_Var_t(al, x.base.base.loc,
                var)));
        }
        process_ignore_tkr_directives(current_procedure_abi_type);

        // Handle the return variable and type
        // First determine the name of the variable: either the function name
        // or result(...)
        std::string return_var_name;
        if (x.m_return_var) {
            if (x.m_return_var->type == AST::exprType::Name) {
                return_var_name = to_lower(((AST::Name_t*)(x.m_return_var))->m_id);
            } else {
                diag.add(diag::Diagnostic(
                    "Return variable must be an identifier",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.m_return_var->base.loc})}));
                throw SemanticAbort();
            }
        } else {
            return_var_name = to_lower(x.m_name);
        }

        // Determine the type of the variable, the type is either specified as
        //     integer function f()
        // or in local variables as
        //     integer :: f
        ASR::asr_t *return_var;
        ASR::symbol_t* return_var_sym = current_scope->get_symbol(return_var_name);
        AST::AttrType_t *return_type = find_return_type(x.m_attributes,
            x.n_attributes, x.base.base.loc, return_var_name, return_var_sym);
        if (current_scope->get_symbol(return_var_name) == nullptr) {
            // The variable is not defined among local variables, extract the
            // type from "integer function f()" and add the variable.
            if (!return_type) {
                diag.add(diag::Diagnostic(
                    "Return type not specified",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.base.base.loc})}));
                throw SemanticAbort();
            }
            ASR::ttype_t *type = nullptr;
            int i_kind = compiler_options.po.default_integer_kind;
            int a_kind = 4;
            if (return_type->m_type == AST::decl_typeType::TypeLogical) {
                a_kind = compiler_options.po.default_integer_kind;
            } else if (return_type->m_type == AST::decl_typeType::TypeReal
                    || return_type->m_type == AST::decl_typeType::TypeComplex) {
                a_kind = compiler_options.po.default_real_kind;
            }
            int a_len = 1;
            ASR::expr_t* len_expr = nullptr;

            if (return_type->m_kind != nullptr) {
                if (return_type->n_kind == 1) {
                    if (return_type->m_kind->m_type == AST::kind_item_typeType::Star) {
                        // character(len=*) — assumed-length
                        if (return_type->m_type != AST::decl_typeType::TypeCharacter) {
                            diag.add(diag::Diagnostic(
                                "Expected initialization expression for kind",
                                diag::Level::Error, diag::Stage::Semantic, {
                                    diag::Label("", {return_type->m_kind->loc})}));
                            throw SemanticAbort();
                        }
                        len_expr = nullptr;
                        a_len = -3; // sentinel for AssumedLength
                    } else if (return_type->m_kind->m_type == AST::kind_item_typeType::Colon) {
                        // character(len=:) — deferred-length
                        if (return_type->m_type != AST::decl_typeType::TypeCharacter) {
                            diag.add(diag::Diagnostic(
                                "Expected initialization expression for kind",
                                diag::Level::Error, diag::Stage::Semantic, {
                                    diag::Label("", {return_type->m_kind->loc})}));
                            throw SemanticAbort();
                        }
                        len_expr = nullptr;
                        a_len = -1; // sentinel for DeferredLength
                    } else {
                        visit_expr(*return_type->m_kind->m_value);
                        len_expr = ASRUtils::EXPR(tmp);
                        if (return_type->m_type == AST::decl_typeType::TypeCharacter) {
                            a_len = ASRUtils::extract_len<SemanticAbort>(len_expr, x.base.base.loc, diag);
                            a_kind = ASRUtils::extract_kind_from_ttype_t(ASRUtils::expr_type(len_expr));
                        } else {
                            a_kind = ASRUtils::extract_kind<SemanticAbort>(len_expr, x.base.base.loc, diag);
                            i_kind = a_kind;
                        }
                    }
                } else if (return_type->m_type == AST::decl_typeType::TypeCharacter) {
                    for (size_t ki = 0; ki < return_type->n_kind; ki++) {
                        std::string arg_name = return_type->m_kind[ki].m_id
                            ? to_lower(return_type->m_kind[ki].m_id) : "";
                        if (arg_name == "len") {
                            visit_expr(*return_type->m_kind[ki].m_value);
                            len_expr = ASRUtils::EXPR(tmp);
                            a_len = ASRUtils::extract_len<SemanticAbort>(
                                len_expr, x.base.base.loc, diag);
                        } else if (arg_name == "kind") {
                            visit_expr(*return_type->m_kind[ki].m_value);
                            ASR::expr_t* kind_expr = ASRUtils::EXPR(tmp);
                            a_kind = ASRUtils::extract_kind<SemanticAbort>(
                                kind_expr, x.base.base.loc, diag);
                        }
                    }
                } else {
                    diag.add(diag::Diagnostic(
                        "Only one kind item supported for now",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.base.base.loc})}));
                    throw SemanticAbort();
                }
            }
            if (a_len != -3 && a_len != -1) {
                // Not AssumedLength or DeferredLength: create a constant len expression
                if (len_expr == nullptr) {
                    len_expr = ASRUtils::EXPR(ASR::make_IntegerConstant_t(al, x.base.base.loc, a_len,
                            ASRUtils::TYPE(ASR::make_Integer_t(al, x.base.base.loc, a_kind))));
                }
            }

            ASR::symbol_t* type_decl = nullptr;
            switch (return_type->m_type) {
                case (AST::decl_typeType::TypeInteger) : {
                    type = ASRUtils::TYPE(ASR::make_Integer_t(al, x.base.base.loc, i_kind));
                    break;
                }
                case (AST::decl_typeType::TypeReal) : {
                    type = ASRUtils::TYPE(ASR::make_Real_t(al, x.base.base.loc, a_kind));
                    break;
                }
                case (AST::decl_typeType::TypeDoublePrecision) : {
                    type = ASRUtils::TYPE(ASR::make_Real_t(al, x.base.base.loc,
                        compiler_options.po.default_double_kind));
                    break;
                }
                case (AST::decl_typeType::TypeComplex) : {
                    type = ASRUtils::TYPE(ASR::make_Complex_t(al, x.base.base.loc, a_kind));
                    break;
                }
                case (AST::decl_typeType::TypeDoubleComplex) : {
                    type = ASRUtils::TYPE(ASR::make_Complex_t(al, x.base.base.loc,
                        compiler_options.po.default_double_kind));
                    break;
                }
                case (AST::decl_typeType::TypeLogical) : {
                    type = ASRUtils::TYPE(ASR::make_Logical_t(al, x.base.base.loc, a_kind));
                    break;
                }
                case (AST::decl_typeType::TypeCharacter) : {
                    // Detect c_char kind for bind(C) return types
                    bool is_c_char_kind = false;
                    if (return_type->m_kind != nullptr) {
                        for (size_t ki = 0; ki < return_type->n_kind; ki++) {
                            std::string arg_name = return_type->m_kind[ki].m_id
                                ? to_lower(return_type->m_kind[ki].m_id) : "";
                            if ((arg_name == "kind" || arg_name == "") &&
                                return_type->m_kind[ki].m_value &&
                                AST::is_a<AST::Name_t>(*return_type->m_kind[ki].m_value) &&
                                to_lower(AST::down_cast<AST::Name_t>(
                                    return_type->m_kind[ki].m_value)->m_id) == "c_char") {
                                is_c_char_kind = true;
                            }
                        }
                    }
                    ASR::string_physical_typeType phys_type =
                        (is_c_char_kind && current_procedure_abi_type == ASR::abiType::BindC)
                        ? ASR::string_physical_typeType::CChar
                        : ASR::string_physical_typeType::DescriptorString;
                    ASR::string_length_kindType len_kind = ASR::string_length_kindType::ExpressionLength;
                    if (a_len == -3) {
                        len_kind = ASR::string_length_kindType::AssumedLength;
                    } else if (a_len == -1 && len_expr == nullptr) {
                        len_kind = ASR::string_length_kindType::DeferredLength;
                    }
                    type = ASRUtils::TYPE(ASR::make_String_t( al, x.base.base.loc, 1,
                        len_expr,
                        len_kind,
                        phys_type));
                    break;
                }
                case (AST::decl_typeType::TypeType) : {
                    if (return_type->m_attr &&
                            AST::is_a<AST::AttrTraitClass_t>(*return_type->m_attr)) {
                        Vec<ASR::dimension_t> dims;
                        dims.reserve(al, 0);
                        bool is_alloc = assgnd_allocatable.count(return_var_name) > 0;
                        bool is_ptr = assgnd_pointer.count(return_var_name) > 0;
                        for (size_t i = 0; i < x.n_attributes; i++) {
                            if (AST::is_a<AST::SimpleAttribute_t>(*x.m_attributes[i])) {
                                auto *sa = AST::down_cast<AST::SimpleAttribute_t>(x.m_attributes[i]);
                                if (sa->m_attr == AST::simple_attributeType::AttrAllocatable) is_alloc = true;
                                else if (sa->m_attr == AST::simple_attributeType::AttrPointer) is_ptr = true;
                            }
                        }
                        type = determine_type(x.base.base.loc, return_var_name,
                            return_type->m_attr, is_ptr, is_alloc, dims, nullptr,
                            type_decl, current_procedure_abi_type);
                        break;
                    }
                    if (return_type->m_attr && return_type->m_attr && return_type->m_attr->type == AST::decl_attributeType::AttrType) {
                        AST::AttrType_t *return_attr_type = AST::down_cast<AST::AttrType_t>(return_type->m_attr);

                        if (return_attr_type->m_type == AST::decl_typeType::TypeList) {
                            ASR::symbol_t *type_declaration;
                            Vec<ASR::dimension_t> dims;
                            dims.reserve(al, 0);
                            std::string sym = "";
                            ASR::ttype_t *contained_type = determine_type(x.base.base.loc, sym, 
                                                                return_attr_type->m_attr, false, 
                                                                false, dims, nullptr /*TODO : pass var_sym of return*/,
                                                                type_declaration, current_procedure_abi_type);

                            type = ASRUtils::TYPE(ASR::make_List_t(al, x.base.base.loc, contained_type));
                            break;
                        }
                    }

                    LCOMPILERS_ASSERT(return_type->m_name);
                    std::string derived_type_name = to_lower(return_type->m_name);
                    ASR::symbol_t *v = current_scope->resolve_symbol(derived_type_name);
                    if (!v) {
                        diag.add(diag::Diagnostic(
                            "Derived type '"
                            + derived_type_name + "' not declared",
                            diag::Level::Error, diag::Stage::Semantic, {
                                diag::Label("", {x.base.base.loc})}));
                        throw SemanticAbort();

                    }
                    if (ASRUtils::is_iso_c_ptr_type_symbol(current_scope, v)) {
                        type_decl = v;
                        type = ASRUtils::make_cptr_type(
                            al, x.base.base.loc, current_scope, v);
                    } else if (ASRUtils::is_iso_c_funptr_type_symbol(
                            current_scope, v)) {
                        type_decl = v;
                        type = ASRUtils::make_cptr_type(
                            al, x.base.base.loc, current_scope, v);
                    } else {
                        type = ASRUtils::make_StructType_t_util(al, x.base.base.loc, v, true);
                        type_decl = v;
                    }
                    break;
                }
                case (AST::decl_typeType::TypeClass) : {
                    bool is_alloc = assgnd_allocatable.count(return_var_name) > 0;
                    bool is_ptr = assgnd_pointer.count(return_var_name) > 0;
                    for (size_t i = 0; i < x.n_attributes; i++) {
                        if (AST::is_a<AST::SimpleAttribute_t>(*x.m_attributes[i])) {
                            auto *sa = AST::down_cast<AST::SimpleAttribute_t>(x.m_attributes[i]);
                            if (sa->m_attr == AST::simple_attributeType::AttrAllocatable) {
                                is_alloc = true;
                            } else if (sa->m_attr == AST::simple_attributeType::AttrPointer) {
                                is_ptr = true;
                            }
                        }
                    }
                    bool class_intrinsic = is_class_intrinsic_ast((AST::decl_attribute_t*)return_type);
                    auto *declaration = return_type->m_name
                        ? ASRUtils::symbol_get_past_external(current_scope->resolve_symbol(
                            to_lower(return_type->m_name))) : nullptr;
                    bool trait_storage = class_intrinsic || (declaration && ASR::is_a<ASR::Trait_t>(*declaration));
                    if (!trait_storage && declaration && ASR::is_a<ASR::Variable_t>(*declaration)) {
                        auto *var_type = ASRUtils::type_get_past_array(
                            ASR::down_cast<ASR::Variable_t>(declaration)->m_type);
                        trait_storage = ASR::is_a<ASR::TypeParameter_t>(*var_type) &&
                            ASR::down_cast<ASR::TypeParameter_t>(var_type)->m_deferred_attr ==
                                ASR::deferred_type_attrType::TraitParameter;
                    }
                    if (!is_alloc && !is_ptr && !trait_storage) {
                        diag.add(diag::Diagnostic(
                            "CLASS variable '" + return_var_name + "' must be dummy, allocatable or pointer",
                            diag::Level::Error, diag::Stage::Semantic, {
                                diag::Label("", {return_type->base.base.loc})}));
                        throw SemanticAbort();
                    }
                    Vec<ASR::dimension_t> dims;
                    dims.reserve(al, 0);
                    type = determine_type(x.base.base.loc, return_var_name,
                        (AST::decl_attribute_t*)return_type, is_ptr, is_alloc, dims, nullptr,
                        type_decl, current_procedure_abi_type);
                    break;
                }
                default :
                    diag.add(diag::Diagnostic(
                        "Return type not supported",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.base.base.loc})}));
                    throw SemanticAbort();
            }

            // Loop through function attributes to catch inline allocatable/pointer declarations
            for (size_t i = 0; i < x.n_attributes; i++) {
                if (AST::is_a<AST::SimpleAttribute_t>(*x.m_attributes[i])) {
                    AST::SimpleAttribute_t *sa = AST::down_cast<AST::SimpleAttribute_t>(x.m_attributes[i]);
                    if (sa->m_attr == AST::simple_attributeType::AttrAllocatable) {
                        if (!ASRUtils::is_allocatable(type)) {
                            type = ASRUtils::TYPE(ASR::make_Allocatable_t(al, x.base.base.loc, type));
                        }
                    } else if (sa->m_attr == AST::simple_attributeType::AttrPointer) {
                        if (!ASRUtils::is_pointer(type)) {
                            type = ASRUtils::TYPE(ASR::make_Pointer_t(al, x.base.base.loc, type));
                        }
                    }
                }
            }

            // Catch standalone declarations (e.g., `allocatable :: value`) parsed earlier in this pass
            bool is_alloc_standalone = assgnd_allocatable.count(return_var_name);
            bool is_ptr_standalone = assgnd_pointer.count(return_var_name);

            if (is_alloc_standalone && !ASRUtils::is_allocatable(type)) {
                type = ASRUtils::TYPE(ASR::make_Allocatable_t(al, x.base.base.loc, type));
            }
            if (is_ptr_standalone && !ASRUtils::is_pointer(type)) {
                type = ASRUtils::TYPE(ASR::make_Pointer_t(al, x.base.base.loc, type));
            }

            // Apply standalone DIMENSION (or other pending attribute-only) declarations
            // parsed earlier in this function's specification part.
            auto pending_it = symbols_having_only_attributes_without_type.find(return_var_name);
            if (pending_it != symbols_having_only_attributes_without_type.end()) {
                ASR::Variable_t *pending_var = ASR::down_cast<ASR::Variable_t>(pending_it->second);
                if (pending_var->m_type && ASRUtils::is_array_t(pending_var->m_type)) {
                    type = make_array_of_declared_element_type(
                        x.base.base.loc, pending_var->m_type,
                        type, current_procedure_abi_type, false);
                }
                symbols_having_only_attributes_without_type.erase(pending_it);
            }

            SetChar variable_dependencies_vec;
            variable_dependencies_vec.reserve(al, 1);
            ASRUtils::collect_variable_dependencies(al, variable_dependencies_vec, type);
            // Add it as a local variable:
            return_var = ASRUtils::make_Variable_t_util(al, x.base.base.loc,
                current_scope, s2c(al, return_var_name), variable_dependencies_vec.p,
                variable_dependencies_vec.size(), ASRUtils::intent_return_var,
                nullptr, nullptr, ASR::storage_typeType::Default, type, type_decl,
                current_procedure_abi_type, ASR::Public, ASR::presenceType::Required,
                false);
            if (take_pending_contiguous(return_var_name)) {
                ASR::down_cast2<ASR::Variable_t>(return_var)->m_contiguous_attr = true;
            }
            current_scope->add_symbol(return_var_name, ASR::down_cast<ASR::symbol_t>(return_var));
        } else {
            bool is_alloc_standalone = assgnd_allocatable.count(return_var_name);
            bool is_ptr_standalone = assgnd_pointer.count(return_var_name);
            ASR::symbol_t* existing_return_sym = current_scope->get_symbol(return_var_name);
            bool is_explicitly_typed = explicitly_typed_variables.count(existing_return_sym) > 0;

            if (return_type && !(x.n_attributes == 0 && compiler_options.implicit_typing && compiler_options.implicit_interface)) {
                // Bypass the duplicate return-type error if the symbol in
                // current_scope was only implicitly created by a standalone
                // attribute statement (e.g., DIMENSION, ALLOCATABLE, POINTER).
                if (is_explicitly_typed) {
                    diag.add(diag::Diagnostic(
                        "Cannot specify the return type twice",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.base.base.loc})}));
                    throw SemanticAbort();
                }
            }
            // Extract the variable from the local scope
            return_var = (ASR::asr_t*) existing_return_sym;
            ASR::Variable_t* return_variable = ASR::down_cast2<ASR::Variable_t>(return_var);
            return_variable->m_intent = ASRUtils::intent_return_var;
            if (return_variable->m_common_block) {
                reject_common_block_function_result(*return_variable);
            }

            if (return_type && !is_explicitly_typed) {
                Vec<ASR::dimension_t> dummy_dims;
                dummy_dims.reserve(al, 0);
                ASR::symbol_t* return_type_decl = nullptr;
                AST::decl_attribute_t *attr = (return_type->m_type == AST::decl_typeType::TypeType &&
                    return_type->m_attr && AST::is_a<AST::AttrTraitClass_t>(*return_type->m_attr))
                    ? return_type->m_attr : (AST::decl_attribute_t*)return_type;
                ASR::ttype_t* declared_type = determine_type(
                    x.base.base.loc, return_var_name,
                    attr, false, false,
                    dummy_dims, nullptr, return_type_decl, current_procedure_abi_type);
                bool was_allocatable = ASRUtils::is_allocatable(return_variable->m_type) || is_alloc_standalone;
                bool was_pointer = ASRUtils::is_pointer(return_variable->m_type) || is_ptr_standalone;
                for (size_t i = 0; i < x.n_attributes; i++) {
                    if (AST::is_a<AST::SimpleAttribute_t>(*x.m_attributes[i])) {
                        AST::SimpleAttribute_t *sa = AST::down_cast<AST::SimpleAttribute_t>(x.m_attributes[i]);
                        if (sa->m_attr == AST::simple_attributeType::AttrAllocatable) {
                            was_allocatable = true;
                        } else if (sa->m_attr == AST::simple_attributeType::AttrPointer) {
                            was_pointer = true;
                        }
                    }
                }
                if (return_type->m_type == AST::decl_typeType::TypeClass &&
                        !was_allocatable && !was_pointer) {
                    diag.add(diag::Diagnostic(
                        "CLASS variable '" + return_var_name + "' must be dummy, allocatable or pointer",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {return_type->base.base.loc})}));
                    throw SemanticAbort();
                }
                if (return_variable->m_type && ASRUtils::is_array_t(return_variable->m_type)) {
                    return_variable->m_type = make_array_of_declared_element_type(
                        x.base.base.loc, return_variable->m_type,
                        declared_type, current_procedure_abi_type, false);
                } else {
                    return_variable->m_type = declared_type;
                }
                if (was_allocatable && !ASRUtils::is_allocatable(return_variable->m_type)) {
                    return_variable->m_type = ASRUtils::TYPE(ASR::make_Allocatable_t(al, x.base.base.loc, return_variable->m_type));
                }
                if (was_pointer && !ASRUtils::is_pointer(return_variable->m_type)) {
                    return_variable->m_type = ASRUtils::TYPE(ASR::make_Pointer_t(al, x.base.base.loc, return_variable->m_type));
                }
                if (return_type_decl != nullptr) {
                    return_variable->m_type_declaration = return_type_decl;
                }
            }

            if (is_alloc_standalone && !ASRUtils::is_allocatable(return_variable->m_type)) {
                return_variable->m_type = ASRUtils::TYPE(ASR::make_Allocatable_t(al, x.base.base.loc, return_variable->m_type));
            }
            if (is_ptr_standalone && !ASRUtils::is_pointer(return_variable->m_type)) {
                return_variable->m_type = ASRUtils::TYPE(ASR::make_Pointer_t(al, x.base.base.loc, return_variable->m_type));
            }
            if (take_pending_contiguous(return_var_name)) {
                return_variable->m_contiguous_attr = true;
            }

            SetChar variable_dependencies_vec;
            variable_dependencies_vec.reserve(al, 1);
            ASRUtils::collect_variable_dependencies(al, variable_dependencies_vec, return_variable->m_type,
                                                    return_variable->m_symbolic_value, return_variable->m_value);
            return_variable->m_dependencies = variable_dependencies_vec.p;
            return_variable->n_dependencies = variable_dependencies_vec.size();
        }
        ASR::asr_t *return_var_ref = ASR::make_Var_t(al, x.base.base.loc,
            ASR::down_cast<ASR::symbol_t>(return_var));
        validate_pending_contiguous();

        // The internal procedures start from this function's implicit
        // typing rules (F2018 8.7 p4).
        if (compiler_options.implicit_typing) {
            implicit_stack.push_back(implicit_dictionary);
        }
        for (size_t i=0; i<x.n_contains; i++) {
            bool current_storage_save = default_storage_save;
            default_storage_save = false;
            std::map<std::string, ASR::ttype_t*> implicit_dictionary_copy = implicit_dictionary;
            std::vector<std::string> current_procedure_args_copy = current_procedure_args;
            current_procedure_args.clear();
            SymbolTable *host_scope = current_scope;
            try {
                visit_program_unit(*x.m_contains[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
                // An abort in the declarations of a procedure leaves its scope
                // current.
                current_scope = host_scope;
            }
            implicit_dictionary = implicit_dictionary_copy;
            current_procedure_args = current_procedure_args_copy;
            default_storage_save = current_storage_save;
        }
        if (compiler_options.implicit_typing) {
            implicit_stack.pop_back();
        }

        // Create and register the function
        if (assgnd_access.count(sym_name)) {
            s_access = assgnd_access[sym_name];
        }

        if (is_interface) {
            deftype = ASR::deftypeType::Interface;
        }

        ASR::symbol_t* existing_sym_check = parent_scope->resolve_symbol(sym_name);
        if (existing_sym_check) {
            existing_sym_check = ASRUtils::symbol_get_past_external(existing_sym_check);
        }
        if (is_pending_generic_procedure(sym_name, parent_scope, false)
            || interface_name == to_lower(sym_name) ||
            (existing_sym_check && ASR::is_a<ASR::GenericProcedure_t>(*existing_sym_check))) {
            // This specific procedure shares its generic interface's name, so
            // it is stored under "<name>~genericprocedure" to avoid clashing
            // with the GenericProcedure symbol in the symbol table. The real
            // external (link) symbol is still "<name>"; the backend recovers it
            // with ASRUtils::strip_genericprocedure_suffix().
            sym_name = sym_name + ASRUtils::genericprocedure_suffix;
        }

        bool is_pure = false, is_module = false, is_elemental = false;
        bool is_impure = false;
        for(size_t i = 0; i < x.n_attributes; i++) {
            switch( x.m_attributes[i]->type ) {
                case AST::decl_attributeType::SimpleAttribute: {
                    AST::SimpleAttribute_t* simple_attr = AST::down_cast<AST::SimpleAttribute_t>(
                        x.m_attributes[i]);
                    if( simple_attr->m_attr == AST::simple_attributeType::AttrPure ) {
                        is_pure = true;
                    } else if( simple_attr->m_attr == AST::simple_attributeType::AttrImpure ) {
                        is_impure = true;
                    } else if( simple_attr->m_attr == AST::simple_attributeType::AttrModule ) {
                        is_module = true;
                    } else if( simple_attr->m_attr == AST::simple_attributeType::AttrElemental ) {
                        is_elemental = true;
                    }
                    break;
                }
                default: {
                    // pass
                    break;
                }
            }
        }
        // F2018 15.8.1: an elemental procedure without the IMPURE prefix is
        // pure.
        if( is_elemental && !is_impure ) {
            is_pure = true;
        }

        SetChar func_deps;
        func_deps.reserve(al, current_function_dependencies.size());
        for( auto& itr: current_function_dependencies ) {
            func_deps.push_back(al, s2c(al, itr));
        }

        bool init_deterministic = (deftype == ASR::deftypeType::Implementation);
        bool init_side_effect_free = (deftype == ASR::deftypeType::Implementation)
                                     || is_pure || is_elemental;
        tmp = ASRUtils::make_Function_t_util(
            /* al */ al, /* loc */ x.base.base.loc,
            /* m_symtab */ current_scope, /* m_name */ s2c(al, to_lower(sym_name)),
            /* m_dependencies  */ func_deps.p, /* n_dependencies */ func_deps.size(),
            /* a_args */ args.p, /* n_args */ args.size(),
            /* m_body */ nullptr, /* n_body */ 0,
            /* m_return_var */ ASRUtils::EXPR(return_var_ref),
            /* m_abi */ current_procedure_abi_type,
            /* m_access */ s_access, /* m_deftype */ deftype,
            /* m_bindc_name */ bindc_name, /* m_elemental */ is_elemental,
            /* m_pure */ is_pure, /* m_module */ is_module,
            /* m_inline */ false, /* m_static */ false,
            /* m_restrictions */ nullptr, /* n_restrictions */ 0,
            /* m_is_restriction */ is_requirement,
            /* m_deterministic */ init_deterministic,
            /* m_side_effect_free */ init_side_effect_free, /* m_c_header */ nullptr,
            /* m_start_name */ x.m_start_name ? x.m_start_name : nullptr,
            /* m_end_name */ x.m_end_name ? x.m_end_name : nullptr
        );

        ASR::symbol_t* func_sym = ASR::down_cast<ASR::symbol_t>(tmp);
        ASR::Function_t* func = ASR::down_cast<ASR::Function_t>(func_sym);
        PureChecks::check_declaration(*func, to_lower(x.m_name), diag,
            compiler_options);
        ElementalChecks::check_procedure(*func, to_lower(x.m_name), diag,
            compiler_options);

        if (parent_scope->get_symbol(sym_name) != nullptr
                && !is_forward_instantiation_procedure(parent_scope->get_symbol(sym_name))) {
            ASR::symbol_t *f1 = parent_scope->get_symbol(sym_name);
            if (ASR::is_a<ASR::ExternalSymbol_t>(*f1)) {
                if (consume_submodule_host_symbol(parent_scope, sym_name)) {
                    // Per F2018 19.5.1.4, a local function in a submodule
                    // shadows a host-associated entity from its parent.
                } else {
                    diag.add(diag::Diagnostic(
                        "Function already defined",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {tmp->loc})}));
                    throw SemanticAbort();
                }
            } else if (ASR::is_a<ASR::Function_t>(*f1)) {
                ASR::Function_t* f2 = ASR::down_cast<ASR::Function_t>(f1);
                if (ASRUtils::get_FunctionType(f2)->m_abi == ASR::abiType::ExternalUndefined ||
                  // TODO: Throw error when interface definition and implementation signatures are different
                    ASRUtils::get_FunctionType(f2)->m_deftype == ASR::deftypeType::Interface) {
                    bool is_placeholder = (f2->n_args == 0 && f2->m_return_var == nullptr);
                    bool was_module_procedure = ASRUtils::get_FunctionType(f2)->m_module;
                    if (!is_placeholder) {
                       if (!ASRUtils::types_equal(f2->m_function_signature, func->m_function_signature, 
                                ASRUtils::get_expr_from_sym(al, f1), ASRUtils::get_expr_from_sym(al, func_sym))) {
                            diag.add(diag::Diagnostic(
                                "Argument(s) or return type mismatch in interface and implementation",
                                diag::Level::Error, diag::Stage::Semantic, {
                                    diag::Label("", {tmp->loc})}));
                            throw SemanticAbort();
                        }
                    }
                    if (is_placeholder) {
                        // Update the placeholder's FunctionType in-place so that
                        // struct member variables still referencing it get the
                        // correct function signature (e.g., return type).
                        ASR::FunctionType_t* placeholder_sig = ASR::down_cast<ASR::FunctionType_t>(
                            f2->m_function_signature);
                        ASR::FunctionType_t* real_sig = ASR::down_cast<ASR::FunctionType_t>(
                            func->m_function_signature);
                        placeholder_sig->m_arg_types = real_sig->m_arg_types;
                        placeholder_sig->n_arg_types = real_sig->n_arg_types;
                        placeholder_sig->m_return_var_type = real_sig->m_return_var_type;
                        placeholder_sig->m_elemental = real_sig->m_elemental;
                        placeholder_sig->m_pure = real_sig->m_pure;
                        placeholder_sig->m_module = real_sig->m_module;
                    }
                    if (!is_placeholder && !was_module_procedure && !in_submodule && deftype != ASR::deftypeType::Interface) {
                        std::vector<Location> locs = {f1->base.loc};
                        std::vector<diag::Label> labels;
                        labels.push_back(diag::Label("", {x.base.base.loc}));
                        labels.push_back(diag::Label("is already defined here", locs, false));
                        diag.add(diag::Diagnostic(
                            "Procedure '" + sym_name + "' is already defined as an interface body",
                            diag::Level::Error, diag::Stage::Semantic, labels));
                        in_Subroutine = false;
                        throw SemanticAbort();
                    }
                    parent_scope->erase_symbol(sym_name);
                } else {
                    diag.add(diag::Diagnostic(
                        "Function already defined",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {tmp->loc})}));
                    throw SemanticAbort();
                }
            } else if (compiler_options.implicit_typing && ASR::is_a<ASR::Variable_t>(*f1)) {
                // function previously added as variable due to implicit typing
                parent_scope->erase_symbol(sym_name);
            } else {
                diag.add(diag::Diagnostic(
                    "Function already defined",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {tmp->loc})}));
                throw SemanticAbort();
            }
        }
        tmp = complete_instantiation_procedure(tmp, parent_scope, x.base);
        handle_save();
        procedure_scope_recovery.checking_traits = true;
        check_runtime_trait_dummies(*ASR::down_cast2<ASR::Function_t>(tmp));
        check_runtime_trait_locals();
        procedure_scope_recovery.checking_traits = false;
        resolve_omp_threadprivate_vars(x.m_items, x.n_items);
        parent_scope->add_symbol(sym_name, ASR::down_cast<ASR::symbol_t>(tmp));

        // Self referencing procedure declarations
        for (size_t i : procedure_decl_indices) {
            try {
                visit_decl_stmt(*x.m_items[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }
        // populate the external_procedures_mapping
        uint64_t hash = get_hash(tmp);
        external_procedures_mapping[hash] = external_procedures;
        external_procedures = saved_external_procedures;
        explicit_intrinsic_procedures_mapping[hash] = explicit_intrinsic_procedures;
        explicit_intrinsic_procedures = saved_explicit_intrinsic_procedures;
        assgnd_presence = saved_assgnd_presence;
        if (subroutine_contains_entry_function(sym_name, x.m_items, x.n_items)) {
            /*
                This subroutine contains an entry function, create
                template function for each entry and a master function
            */
            ASR::Variable_t* result = ASRUtils::EXPR2VAR(func->m_return_var);
            std::vector<std::string> result_names = {result->m_name};
            std::map<std::string, std::string> entry_result;
            for (size_t i = 0; i < x.n_items; i++) {
                if (!AST::is_a<AST::Entry_t>(*x.m_items[i])) continue;
                AST::Entry_t* entry = AST::down_cast<AST::Entry_t>(x.m_items[i]);
                std::string name = to_lower(entry->m_name);
                if (entry->m_return_var) {
                    name = to_lower(AST::down_cast<AST::Name_t>(entry->m_return_var)->m_id);
                }
                entry_result[to_lower(entry->m_name)] = name;
                if (std::find(result_names.begin(), result_names.end(), name) == result_names.end()) {
                    result_names.push_back(name);
                }
                if (current_scope->get_symbol(name) == nullptr) {
                    // an undeclared entry result takes the type of the function result
                    current_scope->add_symbol(name, ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(al,
                        entry->base.base.loc, current_scope, s2c(al, name), nullptr, 0,
                        ASR::intentType::Local, nullptr, nullptr, ASR::storage_typeType::Default,
                        ASRUtils::duplicate_type(al, result->m_type), result->m_type_declaration,
                        ASR::abiType::Source, ASR::accessType::Public, ASR::presenceType::Required, false)));
                }
            }
            for (auto &entry_function: entry_functions[sym_name]) {
                create_template_entry_function(x.base.base.loc, entry_function.first, entry_function_args[entry_function.first],
                    false, result_names, entry_result[entry_function.first]);
            }
            std::vector<AST::arg_t> master_args = perform_argument_mapping(x, sym_name, result_names);

            create_template_entry_function(x.base.base.loc, sym_name+"_main__lcompilers", master_args, true, result_names);
            remove_unused_assumed_length_locals(current_scope);
            clear_non_dummy_ignore_tkr(current_scope);
        }
        try {
            add_class_procedures();
            set_aside_procedure_generic_class_procedures();
            // An external procedure is a program unit.
            if (grandparent_scope->parent == nullptr) {
                add_procedure_generic_class_procedures();
            }
        } catch (SemanticAbort &e) {
            if ( !compiler_options.continue_compilation ) throw e;
        }
        if (x.n_temp_args > 0) {
            add_overloaded_procedures();
            current_scope = grandparent_scope;
        } else {
            current_scope = parent_scope;
        }
        current_procedure_args.clear();
        current_procedure_result = current_procedure_result_copy;
        current_procedure_result_scope = current_procedure_result_scope_copy;
        current_procedure_abi_type = current_procedure_abi_type_copy;
        current_symbol = -1;
        // print_implicit_dictionary(implicit_dictionary);
        // get hash of the function and add it to the implicit_mapping
        if (compiler_options.implicit_typing) {
            uint64_t hash = get_hash(tmp);

            implicit_mapping[hash] = implicit_dictionary;

            implicit_dictionary.clear();
        }
        current_function_dependencies = current_function_dependencies_copy;
        in_Subroutine = false;
        is_template = is_template_copy;
        is_global_save_enabled = is_global_save_enabled_copy;
        explicit_save_symbols = explicit_save_symbols_copy;
        // A templated function is complete; `parent_scope` is the Template
        // built for it. Checked last, once the enclosing context has been
        // restored, so that an abort here leaves the visitor in the same state
        // as a clean return.
        if (x.n_temp_args > 0) {
            check_templated_subprogram_args(parent_scope, function_temp_args,
                x.m_items, x.n_items, "function", x.base.base.loc);
            check_no_save_in_template(parent_scope);
        }
    }

    void visit_Declaration(const AST::Declaration_t& x) {
        visit_DeclarationUtil(x);
    }

    void visit_DeclarationPragma(const AST::DeclarationPragma_t &x) {
        if (compiler_options.ignore_pragma) {
            return;
        }
        if (x.m_type == AST::LFortranPragma) {
            std::string t = x.m_text;
            if (startswith(t, "attributes ")) {
                t = t.substr(11);
                if (startswith(t, "simd :: ")) {
                    t = t.substr(8);
                    // !LF$ attributes simd :: X, Y, Z
                    for (auto &var : string_split(t, ", ")) {
                        simd_variables.push_back(std::pair<std::string, Location>(var, x.base.base.loc));
                    }
                } else {
                    diag.add(diag::Diagnostic(
                        "Only `simd` attribute supported",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.base.base.loc})}));
                    throw SemanticAbort();
                }
            } else {
                diag.add(diag::Diagnostic(
                    "Unsupported LFortran pragma type",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.base.base.loc})}));
                throw SemanticAbort();
            }

        } else if (x.m_type == AST::OMPPragma) {
            if (!compiler_options.openmp) {
                // Sentinel outside --openmp is silenced at tokenizer level;
                // if one reaches here without the flag, treat as a no-op.
                return;
            }
            std::string text = x.m_text;
            // Only the threadprivate declarative directive is meaningful in a
            // specification part. Other OMP directives in this position are
            // either data-environment directives we do not support yet or a
            // user error; keep them rejected.
            if (is_omp_threadprivate_directive(text)) {
                mark_omp_threadprivate_vars(text, x.base.base.loc);
                return;
            }
            diag.add(diag::Diagnostic(
                "openmp directive `" + text + "` is not supported in a "
                "specification part",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        } else if (x.m_type == AST::GCCPragma || x.m_type == AST::DirPragma) {
            if (!allow_ignore_tkr_directives || seen_executable_stmt_for_ignore_tkr) {
                diag.add(diag::Diagnostic(
                    "`ignore_tkr`/`no_arg_check` directive may only appear in a procedure specification part",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.base.base.loc})}));
                throw SemanticAbort();
            }
            if (x.m_type == AST::GCCPragma) {
                parse_gcc_no_arg_check_directive(x.m_text, x.base.base.loc);
            } else {
                parse_dir_ignore_tkr_directive(x.m_text, x.base.base.loc);
            }
        } else {
            diag.add(diag::Diagnostic(
                "The pragma type not supported yet",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }
    }

    void process_simd_variables() {
        for (auto &var : simd_variables) {
            ASR::symbol_t *s = current_scope->get_symbol(var.first);
            Location var_loc = s->base.loc;
            if (s) {
                ASR::ttype_t *t = ASRUtils::symbol_type(s);
                // allocatable
                if (ASR::is_a<ASR::Allocatable_t>(*t)) {
                    diag.add(diag::Diagnostic(
                        "SIMD arrays cannot be allocatable: `" + var.first + "`",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {var_loc})}));
                    if ( !compiler_options.continue_compilation ) throw SemanticAbort();
                    continue;
                }
                // pointers
                if (ASR::is_a<ASR::Pointer_t>(*t)) {
                    diag.add(diag::Diagnostic(
                        "SIMD arrays cannot be pointers: `" + var.first + "`",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {var_loc})}));
                    if ( !compiler_options.continue_compilation ) throw SemanticAbort();
                    continue;
                }
                // array
                if (!ASR::is_a<ASR::Array_t>(*t)) {
                    diag.add(diag::Diagnostic(
                        "The SIMD variable `" + var.first + "` must be an array",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {var_loc})}));
                    if ( !compiler_options.continue_compilation ) throw SemanticAbort();
                    continue;
                }
                ASR::Array_t *a = ASR::down_cast<ASR::Array_t>(t);
                // 1D
                if (a->n_dims != 1) {
                    diag.add(diag::Diagnostic(
                        "SIMD arrays must be 1 dimensional, but `" + var.first +
                        "` has " + std::to_string(a->n_dims) + " dimensions",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {var_loc})}));
                    if ( !compiler_options.continue_compilation ) throw SemanticAbort();
                    continue;
                }
                // compile time constant size
                ASR::dimension_t &dim = a->m_dims[0];
                if (!dim.m_length) {
                    diag.add(diag::Diagnostic(
                        "SIMD array `" + var.first + "` must have an explicit size",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {var_loc})}));
                    if ( !compiler_options.continue_compilation ) throw SemanticAbort();
                    continue;
                }
                bool is_constant = ASR::is_a<ASR::IntegerConstant_t>(*dim.m_length);
                if (!is_constant) {
                    diag.add(diag::Diagnostic(
                        "SIMD array `" + var.first +
                        "` must have a compile-time constant size "
                        "(integer literal or parameter)",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {var_loc})}));
                    if ( !compiler_options.continue_compilation ) throw SemanticAbort();
                    continue;
                }
                // Real or Integer
                ASR::ttype_t *elem_type = a->m_type;
                if (!ASR::is_a<ASR::Real_t>(*elem_type) &&
                    !ASR::is_a<ASR::Integer_t>(*elem_type)) {
                    diag.add(diag::Diagnostic(
                        "SIMD arrays must have Real or Integer element type, but `" +
                        var.first + "` has an incompatible type",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {var_loc})}));
                    if ( !compiler_options.continue_compilation ) throw SemanticAbort();
                    continue;
                }
                // Mark as SIMD array
                LCOMPILERS_ASSERT(ASR::is_a<ASR::Variable_t>(*s));
                ASR::Variable_t* simd_var = ASR::down_cast<ASR::Variable_t>(s);
                simd_var->m_type = ASRUtils::with_changed<ASR::Array_t>(al,
                    simd_var->m_type, [](ASR::Array_t &simd) {
                        simd.m_physical_type = ASR::array_physical_typeType::SIMDArray;
                    });

            } else {
                diag.add(diag::Diagnostic(
                    "The SIMD variable `" + var.first + "` is not declared",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {var_loc})}));
                if ( !compiler_options.continue_compilation ) throw SemanticAbort();
            }

        }
        simd_variables.clear();
    }

    void visit_DerivedType(const AST::DerivedType_t &x) {
        IgnoreTkrScope ignore_tkr_scope(*this, false);
        const std::string name = to_lower(x.m_name);
        check_predefined_trait_name(x.m_name, "derived type", x.base.base.loc);
        dt_name = name;
        binding_dflt_access = ASR::accessType::Public;
        std::string deferred_name = name;
        if (current_module_sym) {
            auto *module = ASR::down_cast<ASR::Module_t>(
                ASRUtils::symbol_get_past_external(current_module_sym));
            deferred_name = std::string(module->m_name) + "_" + name;
        }
        // These queues belong to the declaration, although their bindings are
        // resolved only when its enclosing unit is complete. A rejected type
        // must not leave work targeting its abandoned nominal identity.
        auto saved_entry = [](const auto &bindings, const std::string &key) {
            auto it = bindings.find(key);
            using Map = std::decay_t<decltype(bindings)>;
            return it == bindings.end() ? typename Map::mapped_type{} : it->second;
        };
        auto procedures = saved_entry(class_procedures, name);
        auto attributes = saved_entry(class_deferred_procedures, deferred_name);
        auto generics = saved_entry(generic_class_procedures, name);
        auto generic_access = saved_entry(generic_class_procedure_access, name);
        auto constructors = saved_entry(generic_procedures, name);
        size_t initializers = pending_type_initializers.size();
        try {
            visit_DerivedTypeUtil(x);
        } catch (const SemanticAbort &) {
            auto restore_entry = [](auto &bindings, const std::string &key,
                    auto &saved) {
                if (saved.empty()) {
                    bindings.erase(key);
                } else {
                    bindings[key] = std::move(saved);
                }
            };
            restore_entry(class_procedures, name, procedures);
            restore_entry(class_deferred_procedures, deferred_name, attributes);
            restore_entry(generic_class_procedures, name, generics);
            restore_entry(generic_class_procedure_access, name, generic_access);
            restore_entry(generic_procedures, name, constructors);
            pending_type_initializers.resize(initializers);
            binding_dflt_access = ASR::accessType::Public;
            throw;
        }
        binding_dflt_access = ASR::accessType::Public;
    }

    void visit_Union(const AST::Union_t&x) {
        IgnoreTkrScope ignore_tkr_scope(*this, false);
        dt_name = to_lower(x.m_name);
        SymbolTable *parent_scope = current_scope;
        current_scope = al.make_new<SymbolTable>(parent_scope);
        data_member_names.reserve(al, 0);
        is_derived_type = true;
        // The components of a union are public, whatever the default
        // accessibility of the enclosing module (see visit_DerivedTypeUtil).
        ASR::accessType union_access = dflt_access;
        DefaultAccessScope component_dflt_access(dflt_access);
        PendingAttributeScope pending_attribute_scope(*this);
        for (size_t i=0; i<x.n_items; i++) {
            try {
                this->visit_decl_stmt(*x.m_items[i]);
            } catch (const SemanticAbort&) {
                current_scope = parent_scope;
                is_derived_type = false;
                throw;
            }
        }
        check_runtime_trait_components(current_scope, data_member_names.p,
            data_member_names.size(), false, false, true, parent_scope);

        std::string sym_name = to_lower(x.m_name);
        if (current_scope->get_symbol(sym_name) != nullptr) {
            diag.add(diag::Diagnostic(
                "UnionType already defined",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }
        ASR::symbol_t* parent_sym = nullptr;
        SetChar union_dependencies;
        union_dependencies.reserve(al, 1);
        for( auto& item: current_scope->get_scope() ) {
            // ExternalSymbol means that current module/program
            // already depends on the module of ExternalSymbol
            // present inside Struct's scope. So the order
            // is already established and hence no need to store
            // this ExternalSymbol as a dependency.
            if( ASR::is_a<ASR::ExternalSymbol_t>(*item.second) ) {
                continue;
            }
            char* aggregate_type_name = nullptr;
            if (!ASRUtils::is_unlimited_polymorphic_type(item.second)) {
                LCOMPILERS_ASSERT(ASR::is_a<ASR::Variable_t>(*item.second));
                ASR::Variable_t* var = ASR::down_cast<ASR::Variable_t>(item.second);
                ASR::ttype_t* var_type = ASRUtils::type_get_past_pointer(ASRUtils::symbol_type(item.second));
                if( ASR::is_a<ASR::StructType_t>(*var_type) ) {
                    ASR::symbol_t* sym = var->m_type_declaration;
                    aggregate_type_name = ASRUtils::symbol_name(sym);
                } else if ( ASR::is_a<ASR::UnionType_t>(*var_type) ) {
                    ASR::symbol_t* sym = var->m_type_declaration;
                    aggregate_type_name = ASRUtils::symbol_name(sym);
                } else if ( ASR::is_a<ASR::List_t>(*var_type)
                            || ASR::is_a<ASR::Dict_t>(*var_type) 
                            || ASR::is_a<ASR::Set_t>(*var_type)
                            || ASR::is_a<ASR::Tuple_t>(*var_type)) {

                    diag.add(diag::Diagnostic(
                        "Type `" + ASRUtils::type_to_str_fortran_symbol(var_type, item.second) + "` is not allowed inside Union",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {})}));
                    throw SemanticAbort();
                }
            }
            if( aggregate_type_name ) {
                union_dependencies.push_back(al, aggregate_type_name);
            }
        }

        tmp = ASR::make_Union_t(al, x.base.base.loc, current_scope, 
                                s2c(al, to_lower(x.m_name)), union_dependencies.p, union_dependencies.n,
                                data_member_names.p, data_member_names.n, ASR::abiType::Source,
                                union_access,  nullptr, 0, parent_sym);

        ASR::symbol_t* union_type_sym = ASR::down_cast<ASR::symbol_t>(tmp);
        if (compiler_options.implicit_typing) {
            parent_scope->add_or_overwrite_symbol(sym_name, union_type_sym);
        } else {
            parent_scope->add_symbol(sym_name, union_type_sym);
        }

        current_scope = parent_scope;
        is_derived_type = false;
    }

    void visit_InterfaceProc(const AST::InterfaceProc_t &x) {
        bool old_is_interface = is_interface;
        bool old_in_Subroutine = in_Subroutine;
        std::vector<std::string> old_procedure_args = current_procedure_args;
        // The interface body builds and then clears its own implicit typing
        // rules; the scope containing the interface block keeps its rules.
        std::map<std::string, ASR::ttype_t*> implicit_dictionary_copy = implicit_dictionary;
        is_interface = true;
        visit_program_unit(*x.m_proc);
        is_interface = old_is_interface;
        in_Subroutine = old_in_Subroutine;
        current_procedure_args = old_procedure_args;
        implicit_dictionary = implicit_dictionary_copy;
        // An `optional :: q` statement that precedes the interface body of
        // the dummy procedure `q` is recorded in assgnd_presence; apply it
        // now that `q` has been declared.
        std::string proc_name;
        if (AST::is_a<AST::Subroutine_t>(*x.m_proc)) {
            proc_name = to_lower(AST::down_cast<AST::Subroutine_t>(x.m_proc)->m_name);
        } else if (AST::is_a<AST::Function_t>(*x.m_proc)) {
            proc_name = to_lower(AST::down_cast<AST::Function_t>(x.m_proc)->m_name);
        }
        if (!proc_name.empty() && assgnd_presence.count(proc_name) &&
                assgnd_presence[proc_name] == ASR::presenceType::Optional &&
                std::find(current_procedure_args.begin(),
                    current_procedure_args.end(), proc_name)
                    != current_procedure_args.end()) {
            ASR::symbol_t* proc_sym = current_scope->get_symbol(proc_name);
            if (proc_sym && ASR::is_a<ASR::Function_t>(*proc_sym)) {
                make_optional_procedure_dummy(proc_name,
                    ASR::down_cast<ASR::Function_t>(proc_sym),
                    x.m_proc->base.loc);
                assgnd_presence.erase(proc_name);
            }
        }
        return;
    }

    // Static and operator bindings bind trait requirements, which only an
    // implements statement does; a type's own bindings use NOPASS and GENERIC.
    void visit_DerivedTypeProc(const AST::DerivedTypeProc_t &x) {
        for (size_t i = 0; i < x.n_attr; i++) {
            if (AST::is_a<AST::SimpleAttribute_t>(*x.m_attr[i]) &&
                    AST::down_cast<AST::SimpleAttribute_t>(x.m_attr[i])->m_attr ==
                        AST::simple_attributeType::AttrStatic) {
                diag.semantic_error_label("the static attribute is supported only in "
                    "implements statements; use nopass for a type-bound procedure "
                    "without a passed-object argument", {x.m_attr[i]->base.loc}, "");
                if (!compiler_options.continue_compilation) throw SemanticAbort();
            }
        }
        for (size_t i = 0; i < x.n_symbols; i++) {
            AST::UseSymbol_t *use_sym = AST::down_cast<AST::UseSymbol_t>(
                x.m_symbols[i]);
            ClassProcInfo remote_sym_str;
            remote_sym_str.loc = x.base.base.loc;
            if( x.m_name ) {
                remote_sym_str.name = to_lower(x.m_name);
            } else {
                remote_sym_str.name = to_lower(use_sym->m_remote_sym);
            }
            std::string use_sym_name = "";
            if (use_sym->m_local_rename) {
                use_sym_name = to_lower(use_sym->m_local_rename);
            } else {
                use_sym_name = to_lower(use_sym->m_remote_sym);
            }
            class_procedures[dt_name][use_sym_name]["procedure"] = remote_sym_str;
            ASR::accessType access = binding_dflt_access;
            for( size_t i = 0; i < x.n_attr; i++ ) {
                switch( x.m_attr[i]->type ) {
                    case AST::decl_attributeType::AttrPass: {
                        AST::AttrPass_t* attr_pass = AST::down_cast<AST::AttrPass_t>(x.m_attr[i]);
                        LCOMPILERS_ASSERT(class_procedures[dt_name][use_sym_name].find("pass") == class_procedures[dt_name][use_sym_name].end());
                        class_procedures[dt_name][use_sym_name]["pass"].name = (attr_pass->m_name) ?
                            to_lower(std::string(attr_pass->m_name)) : "";
                        class_procedures[dt_name][use_sym_name]["pass"].loc =  attr_pass->base.base.loc;
                        break ;
                    }
                    case AST::decl_attributeType::SimpleAttribute: {
                        auto &cdf = class_deferred_procedures;
                        std::string new_dt_name = dt_name;
                        // Use module-qualified name
                        if (current_module_sym) {
                            ASR::Module_t* mod = ASR::down_cast<ASR::Module_t>(ASRUtils::symbol_get_past_external(current_module_sym));
                            new_dt_name = std::string(mod->m_name) + "_" + dt_name;
                        }
                        AST::SimpleAttribute_t* attr = AST::down_cast<AST::SimpleAttribute_t>(x.m_attr[i]);
                        if( attr->m_attr == AST::simple_attributeType::AttrDeferred ) {
                            LCOMPILERS_ASSERT(cdf[new_dt_name][use_sym_name].find("deferred") == cdf[new_dt_name][use_sym_name].end());
                            cdf[new_dt_name][use_sym_name]["deferred"] = attr->base.base.loc;
                        } else if (attr->m_attr == AST::simple_attributeType::AttrNoPass) {
                            LCOMPILERS_ASSERT(cdf[new_dt_name][use_sym_name].find("nopass") == cdf[new_dt_name][use_sym_name].end());
                            cdf[new_dt_name][use_sym_name]["nopass"] = attr->base.base.loc;
                        } else if (attr->m_attr == AST::simple_attributeType::AttrPrivate) {
                            access = ASR::accessType::Private;
                        } else if (attr->m_attr == AST::simple_attributeType::AttrPublic) {
                            access = ASR::accessType::Public;
                        }
                        break;
                    }
                    default: {
                        break ;
                    }
                }
            }
            class_procedures[dt_name][use_sym_name]["procedure"].access = access;
        }
    }

    void visit_OperatorProcedure(const AST::OperatorProcedure_t &x) {
        std::string names;
        for (size_t i = 0; i < x.n_names; i++) {
            names += std::string(i ? ", " : "") + x.m_names[i];
        }
        diag.semantic_error_label("operator bindings are supported only in implements "
            "statements; use 'generic :: operator(" +
            instantiation_intrinsic_op_str(x.m_op) + ") => " + names +
            "' for a type-bound operator", {x.base.base.loc}, "");
        if (!compiler_options.continue_compilation) throw SemanticAbort();
    }

    void visit_InitialProcedure(const AST::InitialProcedure_t &x) {
        warn_traits_extension(x.base.base.loc);
        LCOMPILERS_ASSERT(is_derived_type && current_scope->parent);
        SymbolTable *scope = current_scope->parent;
        for (size_t i = 0; i < x.n_names; i++) {
            std::string name = to_lower(x.m_names[i]);
            pending_type_initializers.push_back({scope, current_scope, dt_name, name, x.base.base.loc});
            generic_procedures[dt_name].push_back({name, x.base.base.loc, scope});
        }
    }

    void register_implements_initializers() {
        for (const auto &pending : pending_implements_initializers) {
            ASR::symbol_t *type = pending.scope->get_symbol(pending.type_name);
            if (!type || !ASR::is_a<ASR::Struct_t>(*type)) continue;
            const AST::Implements_t &x = *pending.implements;
            for (size_t i = 0; i < x.n_procedures; i++) {
                if (!AST::is_a<AST::InitialProcedure_t>(*x.m_procedures[i])) continue;
                auto *initial = AST::down_cast<AST::InitialProcedure_t>(x.m_procedures[i]);
                for (size_t j = 0; j < initial->n_names; j++) {
                    std::string procedure = to_lower(initial->m_names[j]);
                    pending_type_initializers.push_back({pending.scope,
                        ASR::down_cast<ASR::Struct_t>(type)->m_symtab, pending.type_name,
                        procedure, initial->base.base.loc});
                    generic_procedures[pending.type_name].push_back(
                        {procedure, initial->base.base.loc, pending.scope});
                }
            }
        }
        pending_implements_initializers.clear();
    }

    void check_type_initializers() {
        std::map<SymbolTable*, std::set<ASR::symbol_t*>> seen;
        for (const auto &binding : pending_type_initializers) {
            try {
                auto *type = binding.scope->get_symbol(binding.type_name);
                if (!type || !ASR::is_a<ASR::Struct_t>(*type) ||
                        ASR::down_cast<ASR::Struct_t>(type)->m_symtab != binding.type_scope) {
                    trait_error("initializer binding requires a complete derived type declaration",
                        binding.loc);
                }
                auto *structure = ASR::down_cast<ASR::Struct_t>(type);
                auto *symbol = binding.scope->resolve_symbol(binding.procedure_name +
                    ASRUtils::genericprocedure_suffix);
                if (!symbol) symbol = binding.scope->resolve_symbol(binding.procedure_name);
                auto *procedure = ASRUtils::trait_method_function(symbol);
                if (!procedure || !procedure->m_return_var) {
                    trait_error("initializer '" + binding.procedure_name +
                        "' must be a function returning type '" + binding.type_name + "'",
                        binding.loc);
                }
                if (!seen[binding.type_scope].insert(&procedure->base).second) {
                    trait_error("initializer '" + binding.procedure_name +
                        "' is declared more than once", binding.loc);
                }
                // A generic initializer has type parameters of its own (E8),
                // which every reference infers.
                if (structure->n_kind_params) {
                    trait_error("parameterized initializer bindings are not implemented yet",
                        binding.loc);
                }
                if (structure->m_is_abstract) {
                    trait_error("an initializer cannot construct an abstract type", binding.loc);
                }
                auto *result_type = ASRUtils::expr_type(procedure->m_return_var);
                if (!ASR::is_a<ASR::StructType_t>(*result_type) ||
                        ASRUtils::is_class_type(result_type) ||
                        ASRUtils::symbol_get_past_external(
                            ASRUtils::get_struct_sym_from_struct_expr(procedure->m_return_var)) != type) {
                    trait_error("initializer '" + binding.procedure_name +
                        "' must return a nonpointer, nonallocatable scalar of type '" +
                        binding.type_name + "'", binding.loc);
                }
                initializer_access[binding.scope][binding.type_name] = structure->m_access;
            } catch (const SemanticAbort &) {
                if (!compiler_options.continue_compilation) throw;
                auto &specifics = generic_procedures[binding.type_name];
                specifics.erase(std::remove_if(specifics.begin(), specifics.end(),
                    [&](const GenericSpecific &specific) {
                        return specific.scope == binding.scope &&
                            specific.name == binding.procedure_name;
                    }), specifics.end());
            }
        }
        pending_type_initializers.clear();
    }

    void fill_interface_proc_names(const AST::Interface_t& x,
                                    std::vector<std::string>& proc_names) {
        for (size_t i = 0; i < x.n_items; i++) {
            AST::interface_item_t *item = x.m_items[i];
            if (AST::is_a<AST::InterfaceModuleProcedure_t>(*item)) {
                AST::InterfaceModuleProcedure_t *proc
                    = AST::down_cast<AST::InterfaceModuleProcedure_t>(item);
                std::set<std::string> items_set;
                for (size_t i = 0; i < proc->n_names; i++) {
                    /* Check signatures of procedures
                    * to ensure there are no two procedures
                    * with same signatures.
                    */
                    char *proc_name = proc->m_names[i];
                    std::string item_proc_name = std::string(proc_name);
                    if (items_set.find(item_proc_name) == items_set.end()) {
                        proc_names.push_back(item_proc_name);
                        items_set.insert(item_proc_name);
                    } else {
                        diag.semantic_error_label("Entity " + item_proc_name
                                                      + " is already present in the interface",
                                                  { item->base.loc },
                                                  " ");
                        throw SemanticAbort();
                    }
                }
            } else if(AST::is_a<AST::InterfaceProc_t>(*item)) {
                visit_interface_item(*item);
                AST::InterfaceProc_t *proc
                    = AST::down_cast<AST::InterfaceProc_t>(item);
                switch(proc->m_proc->type) {
                    case AST::program_unitType::Subroutine: {
                        AST::Subroutine_t* subrout = AST::down_cast<AST::Subroutine_t>(proc->m_proc);
                        char* proc_name = subrout->m_name;
                        proc_names.push_back(std::string(proc_name));
                        break;
                    }
                    case AST::program_unitType::Function: {
                        AST::Function_t* subrout = AST::down_cast<AST::Function_t>(proc->m_proc);
                        char* proc_name = subrout->m_name;
                        proc_names.push_back(std::string(proc_name));
                        break;
                    }
                    default: {
                        LCOMPILERS_ASSERT(false);
                        break;
                    }
                }
            } else {
                diag.add(diag::Diagnostic(
                    "Interface procedure type not imlemented yet",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {item->base.loc})}));
                throw SemanticAbort();
            }
        }
    }

    // The specific procedures named in the interface block `x`, with the
    // current scope, which is the scope of the block.
    std::vector<GenericSpecific> interface_specifics(const AST::Interface_t &x) {
        std::vector<std::pair<std::string, Location>> proc_names;
        fill_interface_proc_names_with_loc(x, proc_names);
        std::vector<GenericSpecific> specifics;
        for (auto &proc_name : proc_names) {
            specifics.push_back({proc_name.first, proc_name.second, current_scope});
        }
        return specifics;
    }

    void fill_interface_proc_names_with_loc(const AST::Interface_t& x,
                                    std::vector<std::pair<std::string, Location>>& proc_names) {
        for (size_t i = 0; i < x.n_items; i++) {
            AST::interface_item_t *item = x.m_items[i];
            if (AST::is_a<AST::InterfaceModuleProcedure_t>(*item)) {
                AST::InterfaceModuleProcedure_t *proc
                    = AST::down_cast<AST::InterfaceModuleProcedure_t>(item);
                std::set<std::string> items_set;
                for (size_t j = 0; j < proc->n_names; j++) {
                    char *proc_name = proc->m_names[j];
                    std::string item_proc_name = std::string(proc_name);
                    if (items_set.find(item_proc_name) == items_set.end()) {
                        proc_names.push_back({item_proc_name, item->base.loc});
                        items_set.insert(item_proc_name);
                    } else {
                        diag.semantic_error_label("Entity " + item_proc_name
                                                      + " is already present in the interface",
                                                  { item->base.loc },
                                                  " ");
                        throw SemanticAbort();
                    }
                }
            } else if(AST::is_a<AST::InterfaceProc_t>(*item)) {
                visit_interface_item(*item);
                AST::InterfaceProc_t *proc
                    = AST::down_cast<AST::InterfaceProc_t>(item);
                switch(proc->m_proc->type) {
                    case AST::program_unitType::Subroutine: {
                        AST::Subroutine_t* subrout = AST::down_cast<AST::Subroutine_t>(proc->m_proc);
                        proc_names.push_back({std::string(subrout->m_name), item->base.loc});
                        break;
                    }
                    case AST::program_unitType::Function: {
                        AST::Function_t* fn = AST::down_cast<AST::Function_t>(proc->m_proc);
                        proc_names.push_back({std::string(fn->m_name), item->base.loc});
                        break;
                    }
                    default: {
                        LCOMPILERS_ASSERT(false);
                        break;
                    }
                }
            } else {
                diag.add(diag::Diagnostic(
                    "Interface procedure type not imlemented yet",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {item->base.loc})}));
                throw SemanticAbort();
            }
        }
    }

    Vec<ASR::ttype_t*> resolve_type_set_members(
            AST::decl_attribute_t **members, size_t count, std::string name) {
        Vec<ASR::ttype_t*> member_types;
        member_types.reserve(al, count);
        // A member is its complete type: kind and, for character, length. A
        // length wildcard is the one member of its kind and any length, so
        // it absorbs the members of its kind and a constant length, wherever
        // they are written.
        auto add_member = [&](ASR::ttype_t *type) {
            for (auto *member : member_types) {
                if (ASRUtils::type_set_members_equal(member, type) ||
                        ASRUtils::type_set_member_admits(member, type)) return;
            }
            if (ASRUtils::is_type_set_length_wildcard(type)) {
                size_t kept = 0;
                for (size_t i = 0; i < member_types.size(); i++) {
                    if (!ASRUtils::type_set_member_admits(type, member_types[i])) {
                        member_types.p[kept++] = member_types[i];
                    }
                }
                member_types.n = kept;
            }
            member_types.push_back(al, type);
        };
        for (size_t j = 0; j < count; j++) {
            if (!AST::is_a<AST::AttrType_t>(*members[j])) {
                trait_error("this type-set member is not implemented yet",
                    members[j]->base.loc);
            }
            auto *attribute = AST::down_cast<AST::AttrType_t>(members[j]);
            if (attribute->m_type == AST::decl_typeType::TypeCharacter) {
                for (auto *type : character_type_set_members(*attribute, name)) {
                    add_member(type);
                }
                continue;
            }
            if (auto category = type_set_kind_wildcard(*attribute)) {
                // `real(*)`, or `real(kind=*)`, is the union of the real
                // types of every kind that this implementation supports.
                const Location &loc = attribute->base.base.loc;
                for (int64_t kind : ASRUtils::supported_kinds(*category)) {
                    add_member(ASRUtils::TYPE(
                        *category == ASR::ttypeType::Integer ? ASR::make_Integer_t(al, loc, kind) :
                        *category == ASR::ttypeType::Real ? ASR::make_Real_t(al, loc, kind) :
                        *category == ASR::ttypeType::Logical ? ASR::make_Logical_t(al, loc, kind) :
                        ASR::make_Complex_t(al, loc, kind)));
                }
                continue;
            }
            Vec<ASR::dimension_t> dims;
            dims.reserve(al, 0);
            ASR::symbol_t *declaration = nullptr;
            ASR::ttype_t *type = determine_type(attribute->base.base.loc,
                name, members[j], false, false, dims, nullptr,
                declaration, current_procedure_abi_type);
            if (ASR::is_a<ASR::StructType_t>(*type)) {
                trait_error("derived types as type-set members are not implemented yet",
                    attribute->base.base.loc);
            } else if (!ASR::is_a<ASR::Integer_t>(*type) && !ASR::is_a<ASR::Real_t>(*type) &&
                    !ASR::is_a<ASR::Complex_t>(*type) && !ASR::is_a<ASR::Logical_t>(*type)) {
                trait_error("this type-set member is not implemented yet",
                    attribute->base.base.loc);
            }
            add_member(type);
        }
        return member_types;
    }

    // The members that a character type-set member stands for. Its length is
    // its first positional or its `len=` type parameter, as in a declaration,
    // and 1 without one. A length of `*`, also written `character*(*)`, is
    // the length wildcard: the one member of its kind and any length. A kind
    // of `*` stands for every kind that this implementation supports
    // (ASRUtils::supported_kinds), as for the other intrinsic types.
    std::vector<ASR::ttype_t*> character_type_set_members(AST::AttrType_t &member,
            std::string &name) {
        const Location &loc = member.base.base.loc;
        if (member.n_kind > 2) {
            trait_error("Syntax error in CHARACTER declaration: at most two type "
                "parameters, 'len' and 'kind', are allowed", loc);
        }
        // The type parameters are checked as in a declaration, with the
        // default kind in place of a kind wildcard, before it is expanded.
        Vec<AST::kind_item_t> items;
        items.reserve(al, member.n_kind);
        bool kind_wildcard = false;
        for (size_t k = 0; k < member.n_kind; k++) {
            AST::kind_item_t item = member.m_kind[k];
            std::string id = item.m_id ? to_lower(item.m_id) : "";
            if (item.m_type == AST::kind_item_typeType::Star &&
                    (id == "kind" || (id.empty() && k == 1))) {
                kind_wildcard = true;
                item.m_type = AST::kind_item_typeType::Value;
                item.m_value = AST::down_cast<AST::expr_t>(
                    AST::make_Num_t(al, item.loc, 1, nullptr));
            }
            items.push_back(al, item);
        }
        ASR::ttype_t *type = nullptr;
        if (member.m_sym == AST::DoubleAsterisk) {
            type = ASRUtils::TYPE(ASR::make_String_t(al, loc, 1, nullptr,
                ASR::string_length_kindType::AssumedLength,
                ASR::string_physical_typeType::DescriptorString));
        } else {
            AST::AttrType_t declared = member;
            declared.m_kind = items.size() ? items.p : nullptr;
            declared.n_kind = items.size();
            Vec<ASR::dimension_t> dims;
            dims.reserve(al, 0);
            ASR::symbol_t *declaration = nullptr;
            type = determine_type(loc, name, &declared.base, false, false, dims,
                nullptr, declaration, current_procedure_abi_type);
        }
        int64_t length = 0;
        if (!ASRUtils::is_type_set_length_wildcard(type) &&
                !ASRUtils::constant_string_length(type, length)) {
            trait_error("character type-set members of nonconstant length are not "
                "implemented yet", loc);
        }
        if (!kind_wildcard) return {type};
        std::vector<ASR::ttype_t*> types;
        for (int64_t kind : ASRUtils::supported_kinds(ASR::ttypeType::String)) {
            auto *string = ASR::down_cast<ASR::String_t>(type);
            types.push_back(ASRUtils::TYPE(ASR::make_String_t(al, type->base.loc, kind,
                string->m_len, string->m_len_kind, string->m_physical_type)));
        }
        return types;
    }

    // The type of a type-set member written with a kind wildcard,
    // `integer(*)`, `real(kind=*)`, `complex(*)` or `logical(*)`; none
    // without a wildcard. Character members are resolved by
    // character_type_set_members.
    std::optional<ASR::ttypeType> type_set_kind_wildcard(const AST::AttrType_t &member) {
        const AST::kind_item_t *wildcard = nullptr;
        for (size_t k = 0; k < member.n_kind; k++) {
            if (member.m_kind[k].m_type == AST::kind_item_typeType::Star) {
                wildcard = &member.m_kind[k];
            }
        }
        if (!wildcard) return std::nullopt;
        if (member.m_type != AST::decl_typeType::TypeInteger &&
                member.m_type != AST::decl_typeType::TypeReal &&
                member.m_type != AST::decl_typeType::TypeComplex &&
                member.m_type != AST::decl_typeType::TypeLogical) {
            trait_error("this type-set member is not implemented yet",
                member.base.base.loc);
        }
        if (member.n_kind != 1 || (wildcard->m_id && to_lower(wildcard->m_id) != "kind")) {
            trait_error("a kind wildcard must be the only type parameter of a "
                "type-set member, as in 'real(*)' or 'real(kind=*)'", wildcard->loc);
        }
        return member.m_type == AST::decl_typeType::TypeInteger ? ASR::ttypeType::Integer :
            member.m_type == AST::decl_typeType::TypeReal ? ASR::ttypeType::Real :
            member.m_type == AST::decl_typeType::TypeLogical ? ASR::ttypeType::Logical :
            ASR::ttypeType::Complex;
    }

    AST::decl_attribute_t *bare_type_set_member(
            const std::string &name, const Location &loc) {
        static const std::map<std::string, AST::decl_typeType> types = {
            {"integer", AST::TypeInteger}, {"real", AST::TypeReal},
            {"complex", AST::TypeComplex}, {"logical", AST::TypeLogical},
            {"character", AST::TypeCharacter}, {"byte", AST::TypeInteger},
            {"doubleprecision", AST::TypeDoublePrecision},
            {"doublecomplex", AST::TypeDoubleComplex}};
        auto type = types.find(name);
        if (type == types.end()) return nullptr;
        Vec<AST::kind_item_t> kind;
        kind.reserve(al, 1);
        if (name == "byte") {
            AST::kind_item_t item;
            item.loc = loc;
            item.m_id = nullptr;
            item.m_value = AST::down_cast<AST::expr_t>(
                AST::make_Num_t(al, loc, 1, nullptr));
            item.m_type = AST::kind_item_typeType::Value;
            kind.push_back(al, item);
        }
        return AST::down_cast<AST::decl_attribute_t>(AST::make_AttrType_t(
            al, loc, type->second, kind.size() ? kind.p : nullptr, kind.size(),
            nullptr, nullptr, AST::None));
    }

    // The declared type of a dummy argument in a conformance diagnostic; a
    // dummy procedure is named by its interface, as it is declared.
    static std::string trait_argument_type_spelling(const ASR::Variable_t &argument,
            ASR::expr_t *expr) {
        if (ASR::is_a<ASR::FunctionType_t>(*ASRUtils::type_get_past_pointer(argument.m_type))) {
            std::string result = "procedure(";
            if (argument.m_type_declaration) {
                result += ASRUtils::symbol_name(
                    ASRUtils::symbol_get_past_external(argument.m_type_declaration));
            }
            result += ")";
            if (ASRUtils::is_pointer(argument.m_type)) result += ", pointer";
            return result;
        }
        return ASRUtils::type_to_str_with_kind(argument.m_type, expr);
    }

    void check_trait_methods(ASR::Trait_t &trait, const Location &loc) {
        // The messages of each name; those of one trait are its overloads,
        // checked where it is declared.
        std::map<std::string, std::vector<ASR::symbol_t*>> methods;
        for (ASR::symbol_t *member : checked_trait_hierarchy(trait, loc).members) {
            auto *method = ASRUtils::trait_method_function(member);
            for (size_t i = 0; i < method->n_args; i++) {
                if (!ASR::is_a<ASR::Var_t>(*method->m_args[i]) ||
                        !ASR::is_a<ASR::Variable_t>(
                            *ASRUtils::symbol_get_past_external(
                                ASR::down_cast<ASR::Var_t>(method->m_args[i])->m_v))) {
                    trait_error("procedure dummy arguments in trait methods "
                        "are not implemented yet", method->base.base.loc);
                }
            }
            if (auto *operation = ASRUtils::trait_member_operation(member)) {
                // Equal requirements of different traits are one requirement.
                for (auto *other : checked_trait_hierarchy(trait, loc).members) {
                    if (other == member) break;
                    auto *previous = ASRUtils::trait_member_operation(other);
                    if (!previous || ASRUtils::get_asr_owner(other) !=
                            ASRUtils::get_asr_owner(member) ||
                            !ASRUtils::same_trait_operation(*previous, *operation)) continue;
                    if (ASRUtils::trait_operation_signatures_equal(
                            *ASRUtils::trait_method_function(other), *method)) {
                        trait_error("duplicate " + ASRUtils::trait_member_display_name(member)
                            + " requirement in trait '" + std::string(ASRUtils::symbol_name(
                                ASRUtils::get_asr_owner(member))) + "'",
                            method->base.base.loc);
                    }
                }
                continue;
            }
            auto &known = methods[ASRUtils::trait_message_name(member)];
            for (auto *previous : known) {
                if (ASRUtils::get_asr_owner(previous) == ASRUtils::get_asr_owner(member)) {
                    continue;
                }
                combine_trait_messages(*ASRUtils::trait_method_function(previous), *method, loc);
            }
            known.push_back(member);
        }
    }

    // The explicit receiver of a trait message is the dummy argument whose
    // declaration has the bare PASS attribute,
    // `type(itself), intent(inout), pass :: object`, at any position and
    // with any name; its Variable records it as pass_attr Pass. A message
    // without one has no receiver. Initializer and operator requirements
    // have none.
    void mark_trait_message_receiver(ASR::Function_t &function,
            AST::decl_stmt_t **items, size_t n_items, const std::string &requirement,
            bool operation) {
        ASR::Variable_t *receiver = nullptr;
        for (size_t i = 0; i < n_items; i++) {
            if (!AST::is_a<AST::Declaration_t>(*items[i])) continue;
            auto *declaration = AST::down_cast<AST::Declaration_t>(items[i]);
            AST::AttrPass_t *pass = nullptr;
            for (size_t j = 0; j < declaration->n_attributes; j++) {
                AST::decl_attribute_t *attribute = declaration->m_attributes[j];
                if (AST::is_a<AST::AttrPass_t>(*attribute)) {
                    if (!pass) pass = AST::down_cast<AST::AttrPass_t>(attribute);
                } else if (AST::is_a<AST::SimpleAttribute_t>(*attribute)) {
                    auto kind = AST::down_cast<AST::SimpleAttribute_t>(attribute)->m_attr;
                    if (kind == AST::simple_attributeType::AttrNoPass) {
                        trait_error("the nopass attribute belongs to the binding of a "
                            "trait message without a receiver, not to a dummy argument; "
                            "the receiver of a message is marked by the pass attribute",
                            attribute->base.loc);
                    }
                }
            }
            if (!pass) continue;
            if (operation) {
                trait_error("the pass attribute marks the receiver of a message; "
                    + requirement + " requirements have no receiver", pass->base.base.loc);
            }
            if (pass->m_name) {
                trait_error("the receiver of trait message '" + requirement +
                    "' is marked by the pass attribute without an argument name",
                    pass->base.base.loc);
            }
            for (size_t j = 0; j < declaration->n_syms; j++) {
                const AST::var_sym_t &symbol = declaration->m_syms[j];
                std::string name = symbol.m_name ? to_lower(symbol.m_name) : "";
                ASR::Variable_t *dummy = nullptr;
                for (size_t k = 0; k < function.n_args; k++) {
                    auto *argument = ASRUtils::expr_to_variable_or_null(function.m_args[k]);
                    if (argument && name == argument->m_name) dummy = argument;
                }
                if (!dummy) {
                    trait_error("the pass attribute marks the receiver of trait message '" +
                        requirement + "', a dummy argument; '" + name + "' is not one",
                        symbol.loc);
                }
                // A second marker of the same dummy is diagnosed below.
                if (receiver && receiver != dummy) {
                    trait_error("trait message '" + requirement + "' marks two receivers, '" +
                        std::string(receiver->m_name) + "' and '" + name +
                        "'; the pass attribute marks exactly one", symbol.loc);
                }
                receiver = dummy;
            }
        }
        if (!receiver) return;
        std::string description = "the receiver '" + std::string(receiver->m_name) +
            "' of trait message '" + requirement + "'";
        const Location &loc = receiver->base.base.loc;
        // Passed-object dummy arguments in abstract trait procedures must not
        // carry an explicit type declaration; they are declared with `pass`.
        for (size_t i = 0; i < n_items; i++) {
            if (!AST::is_a<AST::Declaration_t>(*items[i])) continue;
            auto *declaration = AST::down_cast<AST::Declaration_t>(items[i]);
            if (!declaration->m_vartype) continue;
            for (size_t j = 0; j < declaration->n_syms; j++) {
                const AST::var_sym_t &symbol = declaration->m_syms[j];
                if (!symbol.m_name || to_lower(symbol.m_name) != receiver->m_name) continue;
                if (ASRUtils::contains_trait_itself(receiver->m_type)) {
                    trait_error("passed-object dummy argument '" + std::string(receiver->m_name) +
                        "' of trait message '" + requirement +
                        "' must not have an explicit type declaration; omit 'type(itself)'",
                        declaration->m_vartype->base.loc);
                } else {
                    trait_error("passed-object dummy argument '" + std::string(receiver->m_name) +
                        "' of trait message '" + requirement +
                        "' must not have an explicit type declaration; declare it with 'pass' only",
                        declaration->m_vartype->base.loc);
                }
            }
        }
        if (!ASRUtils::contains_trait_itself(receiver->m_type)) {
            trait_error(description + " must not have an explicit type declaration", loc);
        }
        // Every statement of the message that names the receiver gives it
        // attributes, the PASS declaration as well as separate attribute
        // statements before or after it. Its ASR Variable does not retain all
        // of them (a type(itself) dummy drops POINTER and an attribute
        // statement can be lost when the receiver is declared later), so
        // they are taken from the source.
        bool storage = false, unsupported = false, asynchronous = false,
            contiguous = false, target = false;
        size_t passes = 0, intents = 0;
        ASR::intentType intent = ASR::intentType::Unspecified;
        for (size_t i = 0; i < n_items; i++) {
            if (!AST::is_a<AST::Declaration_t>(*items[i])) continue;
            auto *declaration = AST::down_cast<AST::Declaration_t>(items[i]);
            for (size_t j = 0; j < declaration->n_syms; j++) {
                const AST::var_sym_t &symbol = declaration->m_syms[j];
                if (!symbol.m_name || to_lower(symbol.m_name) != receiver->m_name) continue;
                storage |= symbol.n_dim > 0;
                unsupported |= symbol.n_codim > 0;
                for (size_t k = 0; k < declaration->n_attributes; k++) {
                    AST::decl_attribute_t *attribute = declaration->m_attributes[k];
                    if (AST::is_a<AST::AttrPass_t>(*attribute) && ++passes > 1) {
                        trait_error("the pass attribute marks the receiver '" +
                            std::string(receiver->m_name) + "' of trait message '" +
                            requirement + "' more than once", attribute->base.loc);
                    } else if (AST::is_a<AST::AttrIntent_t>(*attribute)) {
                        if (++intents > 1) {
                            trait_error("the intent of " + description +
                                " is given more than once", attribute->base.loc);
                        }
                        switch (AST::down_cast<AST::AttrIntent_t>(attribute)->m_intent) {
                            case AST::attr_intentType::In:
                                intent = ASR::intentType::In; break;
                            case AST::attr_intentType::Out:
                                intent = ASR::intentType::Out; break;
                            case AST::attr_intentType::InOut:
                                intent = ASR::intentType::InOut; break;
                        }
                    } else if (AST::is_a<AST::AttrDimension_t>(*attribute)) {
                        storage = true;
                    } else if (AST::is_a<AST::AttrCodimension_t>(*attribute)) {
                        unsupported = true;
                    } else if (AST::is_a<AST::SimpleAttribute_t>(*attribute)) {
                        switch (AST::down_cast<AST::SimpleAttribute_t>(attribute)->m_attr) {
                            case AST::simple_attributeType::AttrPointer:
                            case AST::simple_attributeType::AttrAllocatable:
                            case AST::simple_attributeType::AttrValue:
                                storage = true; break;
                            case AST::simple_attributeType::AttrTarget:
                                target = true; break;
                            case AST::simple_attributeType::AttrOptional:
                            case AST::simple_attributeType::AttrVolatile:
                                unsupported = true; break;
                            case AST::simple_attributeType::AttrAsynchronous:
                                asynchronous = true; break;
                            case AST::simple_attributeType::AttrContiguous:
                                contiguous = true; break;
                            default: break;
                        }
                    }
                }
            }
        }
        // The passed-object dummy argument of Fortran (F2018 C760).
        if (storage || ASRUtils::is_array(receiver->m_type) ||
                ASRUtils::is_pointer(receiver->m_type) ||
                ASRUtils::is_allocatable(receiver->m_type) || receiver->m_value_attr) {
            trait_error(description + " must be a scalar without the pointer, allocatable "
                "or value attribute", loc);
        }
        // Only an array can be contiguous (F2018 C830).
        if (contiguous) {
            trait_error(description + " must be a scalar, which cannot have the "
                "contiguous attribute", loc);
        }
        if (unsupported || receiver->m_presence == ASR::presenceType::Optional ||
                receiver->m_is_volatile || receiver->n_codims) {
            trait_error(description + " with the optional, volatile or "
                "codimension attribute is not implemented yet", loc);
        }
        if (asynchronous) {
            trait_error(description + " with the asynchronous attribute is not "
                "implemented yet", loc);
        }
        // An INTENT statement before the declaration of the receiver is not
        // retained by its Variable.
        if (intents == 1) receiver->m_intent = intent;
        if (target) receiver->m_target_attr = true;
        receiver->m_pass_attr = ASR::pass_attrType::Pass;
    }

    // `itself` names the implementing type in the signatures of a trait.
    void declare_trait_itself(SymbolTable *scope, const Location &loc) {
        std::string name = ASRUtils::trait_itself_name;
        auto *type = ASRUtils::TYPE(ASR::make_TypeParameter_t(al, loc, s2c(al, name),
            ASR::deferred_type_attrType::NonExtensible, false));
        scope->add_symbol(name, ASR::down_cast<ASR::symbol_t>(
            ASRUtils::make_Variable_t_util(al, loc, scope, s2c(al, name), nullptr, 0,
                ASR::intentType::In, nullptr, nullptr, ASR::storage_typeType::Default,
                type, nullptr, ASR::abiType::Source, ASR::accessType::Public,
                ASR::presenceType::Required, false)));
    }

    void remove_unused_trait_itself(SymbolTable *scope) {
        for (const auto &entry : scope->get_scope()) {
            auto *method = ASRUtils::trait_method_function(entry.second);
            if (!method) continue;
            for (size_t i = 0; i < method->n_args; i++) {
                if (ASRUtils::contains_trait_itself(ASRUtils::expr_type(method->m_args[i]))) {
                    return;
                }
            }
            if (method->m_return_var && ASRUtils::contains_trait_itself(
                    ASRUtils::expr_type(method->m_return_var))) return;
        }
        scope->erase_symbol(ASRUtils::trait_itself_name);
    }

    AST::decl_stmt_t *trait_itself_declaration(char *name, const Location &loc) {
        auto *type = AST::down_cast<AST::decl_attribute_t>(AST::make_AttrType_t(al, loc,
            AST::decl_typeType::TypeType, nullptr, 0, nullptr,
            s2c(al, ASRUtils::trait_itself_name), AST::None));
        AST::var_sym_t *symbol = al.allocate<AST::var_sym_t>(1);
        symbol->loc = loc;
        symbol->m_name = name;
        symbol->m_dim = nullptr;
        symbol->n_dim = 0;
        symbol->m_codim = nullptr;
        symbol->n_codim = 0;
        symbol->m_length = nullptr;
        symbol->m_initializer = nullptr;
        symbol->m_sym = AST::None;
        symbol->m_spec = nullptr;
        return AST::down_cast<AST::decl_stmt_t>(AST::make_Declaration_t(al, loc,
            type, nullptr, 0, symbol, 1, nullptr));
    }

    // An initializer requirement is a function of its arguments whose result
    // is the implementing type. Its member is named so that no source can
    // call it as a method; its operation identifies it.
    AST::interface_item_t *lower_trait_initializer(const AST::InterfaceInitial_t &x,
            const std::string &name) {
        char *function_name = s2c(al, name);
        Vec<AST::decl_stmt_t*> items;
        items.reserve(al, x.n_items + 1);
        for (size_t i = 0; i < x.n_items; i++) items.push_back(al, x.m_items[i]);
        items.push_back(al, trait_itself_declaration(function_name, x.base.base.loc));
        auto *function = AST::make_Function_t(al, x.base.base.loc, function_name,
            x.m_args, x.n_args, nullptr, 0, nullptr, nullptr, x.m_trivia,
            items.p, items.size(), nullptr, 0, nullptr, 0);
        return AST::down_cast<AST::interface_item_t>(AST::make_InterfaceProc_t(al,
            x.base.base.loc, AST::down_cast<AST::program_unit_t>(function)));
    }

    // The generic message `x` declared as the trait member `name`. A function
    // without a RESULT clause keeps its result variable.
    AST::interface_item_t *rename_trait_message(const AST::InterfaceProc_t &x,
            const char *name) {
        auto *source = AST::down_cast<AST::TraitProcedure_t>(x.m_proc);
        AST::program_unit_t *procedure;
        if (AST::is_a<AST::Function_t>(*source->m_procedure)) {
            auto *function = al.make_new<AST::Function_t>(
                *AST::down_cast<AST::Function_t>(source->m_procedure));
            if (!function->m_return_var) {
                function->m_return_var = AST::down_cast<AST::expr_t>(AST::make_Name_t(al,
                    function->base.base.loc, function->m_name, nullptr, 0));
            }
            function->m_name = const_cast<char*>(name);
            procedure = &function->base;
        } else {
            auto *subroutine = al.make_new<AST::Subroutine_t>(
                *AST::down_cast<AST::Subroutine_t>(source->m_procedure));
            subroutine->m_name = const_cast<char*>(name);
            procedure = &subroutine->base;
        }
        auto *renamed = al.make_new<AST::TraitProcedure_t>(*source);
        renamed->m_procedure = procedure;
        return AST::down_cast<AST::interface_item_t>(AST::make_InterfaceProc_t(al,
            x.base.base.loc, &renamed->base));
    }

    // The overloaded generic messages of each name (E6) are all functions or
    // all subroutines, and every two are distinguishable: by the rules for
    // the specifics of a generic interface, with the receivers as
    // passed-object dummies.
    void check_trait_message_overloads(ASR::Trait_t &trait,
            const std::map<std::string, std::vector<std::pair<std::string, Location>>>
                &overloads) {
        for (const auto &[name, members] : overloads) {
            for (size_t i = 0; i < members.size(); i++) {
                for (size_t j = i + 1; j < members.size(); j++) {
                    auto *fa = ASRUtils::trait_method_function(
                        trait.m_symtab->get_symbol(members[i].first));
                    auto *fb = ASRUtils::trait_method_function(
                        trait.m_symtab->get_symbol(members[j].first));
                    if (!fa || !fb) continue;
                    std::string error;
                    if (bool(fa->m_return_var) != bool(fb->m_return_var)) {
                        error = "overloaded generic messages '" + name + "' of trait '" +
                            std::string(trait.m_name) + "' must all be functions or all "
                            "subroutines";
                    } else if (!generic_procedures_distinguishable(fa,
                            ASRUtils::trait_message_receiver(*fa), fb,
                            ASRUtils::trait_message_receiver(*fb))) {
                        error = "overloaded generic messages '" + name +
                            "' of trait '" + std::string(trait.m_name) + "' are not "
                            "distinguishable: some types that their generic parameters admit "
                            "make a reference match both";
                    }
                    if (error.empty()) continue;
                    diag.add(diag::Diagnostic(error, diag::Level::Error,
                        diag::Stage::Semantic, {diag::Label("", {members[j].second}),
                            diag::Label("other declaration", {members[i].second}, false)}));
                    if (!compiler_options.continue_compilation) throw SemanticAbort();
                }
            }
        }
    }

    AST::interface_item_t *lower_trait_operator(const AST::InterfaceOperator_t &x,
            const std::string &name) {
        if (!AST::is_a<AST::Function_t>(*x.m_proc)) {
            trait_error("an operator requirement must be a function", x.base.base.loc);
        }
        auto *source = AST::down_cast<AST::Function_t>(x.m_proc);
        auto *function = AST::make_Function_t(al, source->base.base.loc, s2c(al, name),
            source->m_args, source->n_args, source->m_attributes, source->n_attributes,
            source->m_return_var, source->m_bind, source->m_trivia, source->m_items,
            source->n_items, source->m_contains, source->n_contains, nullptr, 0,
            source->m_start_name, source->m_end_name);
        return AST::down_cast<AST::interface_item_t>(AST::make_InterfaceProc_t(al,
            x.base.base.loc, AST::down_cast<AST::program_unit_t>(function)));
    }

    ASR::type_set_operation_t *trait_operator_operation(AST::intrinsicopType op,
            const Location &loc) {
        switch (op) {
            case AST::intrinsicopType::PLUS:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetBinary_t(al, loc, ASR::binopType::Add));
            case AST::intrinsicopType::MINUS:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetBinary_t(al, loc, ASR::binopType::Sub));
            case AST::intrinsicopType::STAR:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetBinary_t(al, loc, ASR::binopType::Mul));
            case AST::intrinsicopType::DIV:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetBinary_t(al, loc, ASR::binopType::Div));
            case AST::intrinsicopType::POW:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetBinary_t(al, loc, ASR::binopType::Pow));
            case AST::intrinsicopType::EQ:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetComparison_t(al, loc, ASR::cmpopType::Eq));
            case AST::intrinsicopType::NOTEQ:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetComparison_t(al, loc, ASR::cmpopType::NotEq));
            case AST::intrinsicopType::LT:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetComparison_t(al, loc, ASR::cmpopType::Lt));
            case AST::intrinsicopType::LTE:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetComparison_t(al, loc, ASR::cmpopType::LtE));
            case AST::intrinsicopType::GT:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetComparison_t(al, loc, ASR::cmpopType::Gt));
            case AST::intrinsicopType::GTE:
                return ASR::down_cast<ASR::type_set_operation_t>(
                    ASR::make_TypeSetComparison_t(al, loc, ASR::cmpopType::GtE));
            default:
                trait_error("trait requirements for this operator are not implemented yet",
                    loc);
        }
    }

    void visit_Trait(const AST::Trait_t &x) {
        warn_traits_extension(x.base.base.loc);
        if (scoping_unit_kind != ScopingUnitKind::Module &&
                scoping_unit_kind != ScopingUnitKind::Program) {
            trait_error("trait declarations currently require a module or main program scope", x.base.base.loc);
        }
        std::string name = to_lower(x.m_name);
        check_predefined_trait_name(x.m_name, "trait", x.base.base.loc);
        ASR::symbol_t *previous = current_scope->get_symbol(name);
        // An access statement does not declare an entity, so with implicit
        // typing it leaves behind an implicitly typed variable that the trait
        // declaration replaces.
        bool replaces_implicit_variable = previous != nullptr
            && compiler_options.implicit_typing
            && ASR::is_a<ASR::Variable_t>(*previous)
            && explicitly_typed_variables.find(previous) == explicitly_typed_variables.end();
        if (previous && !replaces_implicit_variable) {
            trait_error("trait '" + name + "' is already declared",
                x.base.base.loc);
        }
        SymbolTable *parent = current_scope;
        ASR::accessType saved_access = dflt_access;
        current_scope = al.make_new<SymbolTable>(parent);
        ASR::symbol_t *trait = ASR::down_cast<ASR::symbol_t>(
            ASR::make_Trait_t(al, x.base.base.loc, current_scope,
                s2c(al, name), nullptr, 0,
                assgnd_access.count(name) ? assgnd_access[name] : saved_access,
                ASR::trait_kindType::UniversalTrait, nullptr, 0, nullptr, 0, nullptr, 0,
                s2c(al, declared_qualified_name(x.m_name))));
        parent->add_or_overwrite_symbol(name, trait);
        dflt_access = ASR::accessType::Public;
        try {
            auto *trait_definition = ASR::down_cast<ASR::Trait_t>(trait);
            Vec<ASR::ttype_t*> member_types;
            member_types.reserve(al, 1);
            for (size_t i = 0; i < x.n_items; i++) {
                if (!AST::is_a<AST::InterfaceTypeSet_t>(*x.m_items[i])) continue;
                if (x.n_items != 1 || x.n_parents) {
                    trait_error("type-set trait composition and inheritance "
                        "are not implemented yet", x.m_items[i]->base.loc);
                }
                trait_definition->m_kind = ASR::trait_kindType::IntrinsicTypeSet;
                auto *set = AST::down_cast<AST::InterfaceTypeSet_t>(x.m_items[i]);
                member_types = resolve_type_set_members(
                    set->m_member_types, set->n_member_types, name);
            }
            trait_definition->m_member_types = member_types.p;
            trait_definition->n_member_types = member_types.size();
            // An associated type, `type :: Element`, is a type parameter of
            // the trait's scope that each implementation infers from the
            // bindings of the messages that use it.
            for (size_t i = 0; i < x.n_items; i++) {
                if (!AST::is_a<AST::InterfaceAssociatedType_t>(*x.m_items[i])) continue;
                auto *declared = AST::down_cast<AST::InterfaceAssociatedType_t>(x.m_items[i]);
                std::string type_name = to_lower(declared->m_name);
                if (type_name == ASRUtils::trait_itself_name) {
                    trait_error("'itself' is the type that implements a trait; it cannot "
                        "be declared as an associated type", declared->base.base.loc);
                }
                if (type_name == name || current_scope->get_symbol(type_name)) {
                    trait_error("associated type '" + type_name + "' of trait '" + name +
                        "' is already declared", declared->base.base.loc);
                }
                ASR::ttype_t *type = ASRUtils::TYPE(ASR::make_TypeParameter_t(al,
                    declared->base.base.loc, s2c(al, type_name),
                    ASR::deferred_type_attrType::NonExtensible, false));
                current_scope->add_symbol(type_name, ASR::down_cast<ASR::symbol_t>(
                    ASRUtils::make_Variable_t_util(al, declared->base.base.loc,
                        current_scope, s2c(al, type_name), nullptr, 0, ASRUtils::intent_in,
                        nullptr, nullptr, ASR::storage_typeType::Default, type, nullptr,
                        ASR::abiType::Source, ASR::accessType::Public,
                        ASR::presenceType::Required, false)));
            }
            Vec<ASR::symbol_t*> parents;
            parents.reserve(al, x.n_parents);
            for (size_t i = 0; i < x.n_parents; i++) {
                auto *parent_definition = resolve_trait(x.m_parents[i], x.base.base.loc);
                if (parent_definition->m_kind == ASR::trait_kindType::IntrinsicTypeSet) {
                    trait_error("type-set trait composition and inheritance "
                        "are not implemented yet", x.base.base.loc);
                }
                if (ASRUtils::trait_has_associated_types(*parent_definition)) {
                    trait_error("extending trait '" + to_lower(x.m_parents[i]) +
                        "', which has associated types, is not implemented yet",
                        x.base.base.loc);
                }
                ASR::symbol_t *parent_trait = parent->resolve_symbol(
                    to_lower(x.m_parents[i]));
                parents.push_back(al, parent_trait);
                ASRUtils::insert_module_dependency(
                    parent_trait, al, current_module_dependencies);
            }
            trait_definition->m_parents = parents.p;
            trait_definition->n_parents = parents.size();
            checked_trait_hierarchy(*trait_definition, x.base.base.loc);
            bool universal = trait_definition->m_kind == ASR::trait_kindType::UniversalTrait;
            if (universal) declare_trait_itself(current_scope, x.base.base.loc);
            Vec<ASR::trait_operation_t> operations;
            operations.reserve(al, x.n_items);
            // The declarations of each message name: the generic messages
            // of a name declared more than once are overloaded (E6).
            std::map<std::string, std::vector<const AST::program_unit_t*>> declarations;
            for (size_t i = 0; i < x.n_items; i++) {
                if (!AST::is_a<AST::InterfaceProc_t>(*x.m_items[i])) continue;
                const AST::program_unit_t *declared =
                    AST::down_cast<AST::InterfaceProc_t>(x.m_items[i])->m_proc;
                const AST::program_unit_t *body = AST::is_a<AST::TraitProcedure_t>(*declared)
                    ? AST::down_cast<AST::TraitProcedure_t>(declared)->m_procedure : declared;
                const char *declared_name = AST::is_a<AST::Function_t>(*body)
                    ? AST::down_cast<AST::Function_t>(body)->m_name
                    : AST::is_a<AST::Subroutine_t>(*body)
                        ? AST::down_cast<AST::Subroutine_t>(body)->m_name : nullptr;
                if (declared_name) declarations[to_lower(declared_name)].push_back(declared);
            }
            // The member keys and locations of the overloads of each name.
            std::map<std::string, std::vector<std::pair<std::string, Location>>> overloads;
            for (size_t i = 0; i < x.n_items; i++) {
                AST::interface_item_t *item = x.m_items[i];
                if (AST::is_a<AST::InterfaceTypeSet_t>(*item) ||
                        AST::is_a<AST::InterfaceAssociatedType_t>(*item)) continue;
                ASR::type_set_operation_t *operation = nullptr;
                std::string member_name;
                if (AST::is_a<AST::InterfaceInitial_t>(*item) ||
                        AST::is_a<AST::InterfaceOperator_t>(*item)) {
                    if (!universal) {
                        trait_error("a type-set trait cannot declare initializer or "
                            "operator requirements", item->base.loc);
                    }
                    if (AST::is_a<AST::InterfaceInitial_t>(*item)) {
                        // Member names are part of the trait's interface,
                        // identical in every compilation.
                        member_name = current_scope->get_unique_name("~initial", false);
                        operation = ASR::down_cast<ASR::type_set_operation_t>(
                            ASR::make_TypeSetConversion_t(al, item->base.loc));
                        item = lower_trait_initializer(
                            *AST::down_cast<AST::InterfaceInitial_t>(item), member_name);
                    } else {
                        auto *source = AST::down_cast<AST::InterfaceOperator_t>(item);
                        operation = trait_operator_operation(source->m_op, item->base.loc);
                        member_name = current_scope->get_unique_name(
                            intrinsic2str[source->m_op], false);
                        item = lower_trait_operator(*source, member_name);
                    }
                }
                if (!AST::is_a<AST::InterfaceProc_t>(*item)) {
                    trait_error("a trait must contain procedure signatures",
                        item->base.loc);
                }
                AST::program_unit_t *procedure =
                    AST::down_cast<AST::InterfaceProc_t>(item)->m_proc;
                if (AST::is_a<AST::TraitProcedure_t>(*procedure)) {
                    procedure = AST::down_cast<AST::TraitProcedure_t>(procedure)->m_procedure;
                }
                AST::decl_stmt_t **items;
                size_t n_items;
                const char *procedure_name;
                if (AST::is_a<AST::Function_t>(*procedure)) {
                    auto *function = AST::down_cast<AST::Function_t>(procedure);
                    items = function->m_items;
                    n_items = function->n_items;
                    procedure_name = function->m_name;
                } else {
                    auto *subroutine = AST::down_cast<AST::Subroutine_t>(procedure);
                    items = subroutine->m_items;
                    n_items = subroutine->n_items;
                    procedure_name = subroutine->m_name;
                }
                // The name that a message declares; its member key differs
                // for overloaded generic messages.
                std::string message = to_lower(procedure_name);
                auto declared = declarations.find(message);
                if (!operation && declared != declarations.end() &&
                        declared->second.size() > 1) {
                    // The k-th of overloaded generic messages (E6) is the
                    // member keyed `name~k`, which the trait's overload set
                    // of the name lists; the key has no meaning.
                    auto &keys = overloads[message];
                    auto generic = [](const AST::program_unit_t *unit) {
                        return AST::is_a<AST::TraitProcedure_t>(*unit);
                    };
                    const AST::program_unit_t *unit =
                        AST::down_cast<AST::InterfaceProc_t>(item)->m_proc;
                    if (unit != declared->second[0] &&
                            (!generic(declared->second[0]) || !generic(unit))) {
                        trait_error("overloaded declarations of trait method '" +
                            message + "' are not implemented yet unless every one "
                            "is a generic message", procedure->base.loc);
                    }
                    if (generic(unit)) {
                        procedure_name = s2c(al, message + "~" +
                            std::to_string(keys.size() + 1));
                        item = rename_trait_message(
                            *AST::down_cast<AST::InterfaceProc_t>(item), procedure_name);
                        keys.push_back({procedure_name, procedure->base.loc});
                    }
                }
                for (size_t j = 0; j < n_items; j++) {
                    if (AST::is_executable_stmt(*items[j])) {
                        trait_error("a trait procedure cannot have an executable body",
                            items[j]->base.loc);
                    }
                }
                {
                    // Restored even when the signature is abandoned with an
                    // error under --continue-compilation.
                    struct RestoreSignatureFlag {
                        bool &flag;
                        bool saved;
                        ~RestoreSignatureFlag() { flag = saved; }
                    } restore{in_trait_signature, in_trait_signature};
                    in_trait_signature = true;
                    visit_interface_item(*item);
                }
                {
                    auto *function = ASRUtils::trait_method_function(current_scope->get_symbol(
                        operation ? member_name : to_lower(procedure_name)));
                    if (function) {
                        mark_trait_message_receiver(*function, items, n_items,
                            operation ? ASRUtils::trait_operation_display_name(*operation)
                                : message, operation != nullptr);
                    }
                }
                if (!operation) {
                    auto *function = ASRUtils::trait_method_function(
                        current_scope->get_symbol(to_lower(procedure_name)));
                    size_t receiver = function ? ASRUtils::trait_message_receiver(*function) : 0;
                    ASR::Variable_t *unmarked = nullptr;
                    bool itself = function && function->m_return_var &&
                        ASRUtils::contains_trait_itself(
                            ASRUtils::expr_type(function->m_return_var));
                    for (size_t j = 0; function && j < function->n_args; j++) {
                        if (j == receiver || !ASRUtils::contains_trait_itself(
                                ASRUtils::expr_type(function->m_args[j]))) continue;
                        itself = true;
                        if (!unmarked) unmarked = ASRUtils::expr_to_variable_or_null(
                            function->m_args[j]);
                    }
                    if (itself && receiver == function->n_args && unmarked) {
                        trait_error("type(itself) dummy argument '" +
                            std::string(unmarked->m_name) + "' of trait message '" +
                            message + "' is not its receiver: the receiver "
                            "is declared with the pass attribute, `pass :: " +
                            std::string(unmarked->m_name) + "`; other uses of type(itself) "
                            "in a message are not implemented yet", item->base.loc);
                    }
                    if (itself) {
                        trait_error("type(itself) in a message of a trait is not "
                            "implemented yet except for its receiver; it is supported in "
                            "initializer and operator requirements", item->base.loc);
                    }
                }
                if (operation) {
                    auto *member = current_scope->get_symbol(member_name);
                    auto *function = ASRUtils::trait_method_function(member);
                    LCOMPILERS_ASSERT(function);
                    if (ASRUtils::trait_method_template(*function)) {
                        trait_error("generic initializer and operator requirements "
                            "are not implemented yet", item->base.loc);
                    }
                    if (!ASR::is_a<ASR::TypeSetConversion_t>(*operation)) {
                        if (function->n_args != 2) {
                            trait_error(ASRUtils::trait_operation_display_name(*operation) +
                                " requirements with other than two operands are not "
                                "implemented yet", item->base.loc);
                        }
                        bool itself = false;
                        for (size_t j = 0; j < function->n_args; j++) {
                            itself |= ASRUtils::contains_trait_itself(
                                ASRUtils::expr_type(function->m_args[j]));
                        }
                        if (!itself) {
                            trait_error("an operand of " +
                                ASRUtils::trait_operation_display_name(*operation) +
                                " must have type itself", item->base.loc);
                        }
                        if (!function->m_return_var) {
                            trait_error("an operator requirement must be a function",
                                item->base.loc);
                        }
                        // As for a defined operator (F2018 15.4.3.4.2).
                        for (size_t j = 0; j < function->n_args; j++) {
                            ASR::symbol_t *dummy = ASR::is_a<ASR::Var_t>(*function->m_args[j])
                                ? ASR::down_cast<ASR::Var_t>(function->m_args[j])->m_v : nullptr;
                            if (!dummy || !ASR::is_a<ASR::Variable_t>(*dummy)) {
                                trait_error("the operands of " +
                                    ASRUtils::trait_operation_display_name(*operation) +
                                    " must be data objects", item->base.loc);
                            }
                            auto *operand = ASR::down_cast<ASR::Variable_t>(dummy);
                            std::string description = "operand '" + std::string(operand->m_name) +
                                "' of " + ASRUtils::trait_operation_display_name(*operation);
                            if (operand->m_presence == ASR::presenceType::Optional) {
                                trait_error(description + " cannot be optional",
                                    operand->base.base.loc);
                            }
                            if (operand->m_intent != ASR::intentType::In &&
                                    !operand->m_value_attr) {
                                trait_error(description +
                                    " must have intent(in) or the value attribute",
                                    operand->base.base.loc);
                            }
                        }
                    }
                    ASR::trait_operation_t entry;
                    entry.loc = item->base.loc;
                    entry.m_member = member;
                    entry.m_operation = operation;
                    operations.push_back(al, entry);
                }
            }
            trait_definition->m_operations = operations.p;
            trait_definition->n_operations = operations.size();
            Vec<ASR::trait_overload_t> overload_sets;
            overload_sets.reserve(al, overloads.size());
            for (const auto &[message, keys] : overloads) {
                ASR::trait_overload_t set;
                set.loc = keys.front().second;
                set.m_name = s2c(al, message);
                Vec<ASR::symbol_t*> members;
                members.reserve(al, keys.size());
                for (const auto &key : keys) {
                    // A declaration abandoned under --continue-compilation
                    // has no member.
                    if (auto *member = current_scope->get_symbol(key.first)) {
                        members.push_back(al, member);
                    }
                }
                if (members.size() < 2) continue;
                set.m_members = members.p;
                set.n_members = members.size();
                overload_sets.push_back(al, set);
            }
            trait_definition->m_overloads = overload_sets.p;
            trait_definition->n_overloads = overload_sets.size();
            if (universal) remove_unused_trait_itself(current_scope);
            check_trait_message_overloads(*trait_definition, overloads);
            check_trait_methods(*trait_definition, x.base.base.loc);
            check_trait_associated_types(*trait_definition, x);
        } catch (const SemanticAbort &) {
            current_scope = parent;
            dflt_access = saved_access;
            parent->erase_symbol(name);
            throw;
        }
        current_scope = parent;
        dflt_access = saved_access;
        // A trait with associated types is a generic constraint only; it
        // has no runtime views.
        if (ASR::down_cast<ASR::Trait_t>(trait)->m_kind ==
                ASR::trait_kindType::UniversalTrait &&
                !ASRUtils::trait_has_associated_types(*ASR::down_cast<ASR::Trait_t>(trait))) {
            create_runtime_trait_contract(ASR::down_cast<ASR::Trait_t>(trait));
            create_trait_dictionary_contract(ASR::down_cast<ASR::Trait_t>(trait));
        }
        tmp = &trait->base;
    }

    // Each associated type is inferred from the bindings of the messages that
    // use it as the type of a dummy argument or of the result.
    void check_trait_associated_types(ASR::Trait_t &trait, const AST::Trait_t &x) {
        for (auto *declaration : ASRUtils::trait_declared_associated_types(trait)) {
            bool used = false;
            for (const auto &entry : trait.m_symtab->get_scope()) {
                auto *method = ASRUtils::trait_method_function(entry.second);
                if (!method || ASR::is_a<ASR::Variable_t>(*entry.second)) continue;
                if (ASRUtils::trait_method_template(*method)) {
                    for (size_t i = 0; i < method->n_args; i++) {
                        if (ASRUtils::trait_associated_type(method->m_args[i])) {
                            trait_error("generic methods using associated types are "
                                "not implemented yet", method->base.base.loc);
                        }
                    }
                }
                for (size_t i = 0; i < method->n_args; i++) {
                    used |= ASRUtils::trait_associated_type(method->m_args[i]) == declaration;
                }
                used |= method->m_return_var &&
                    ASRUtils::trait_associated_type(method->m_return_var) == declaration;
            }
            if (!used) {
                Location loc = x.base.base.loc;
                for (size_t i = 0; i < x.n_items; i++) {
                    if (AST::is_a<AST::InterfaceAssociatedType_t>(*x.m_items[i]) &&
                            to_lower(AST::down_cast<AST::InterfaceAssociatedType_t>(
                                x.m_items[i])->m_name) == ASRUtils::symbol_name(declaration)) {
                        loc = x.m_items[i]->base.loc;
                    }
                }
                trait_error("associated type '" + std::string(ASRUtils::symbol_name(
                    declaration)) + "' of trait '" + std::string(trait.m_name) +
                    "' is not used by any of its methods, so it cannot be inferred", loc);
            }
        }
    }

    void visit_TraitProcedure(const AST::TraitProcedure_t &x) {
        warn_traits_extension(x.base.base.loc);
        std::set<std::string> parameters;
        std::vector<std::vector<ASR::symbol_t*>> parameter_traits(x.n_parameters);
        std::vector<Vec<ASR::ttype_t*>> parameter_members(x.n_parameters);
        // `{Trait :: P}` declares a trait parameter (E1); `{P :: U}`, with P
        // an earlier trait parameter, a conformance constraint (E2).
        std::set<std::string> trait_parameters;
        std::vector<std::string> conformance_to(x.n_parameters);
        std::set<std::string> all_parameters;
        for (size_t i = 0; i < x.n_parameters; i++) {
            all_parameters.insert(to_lower(x.m_parameters[i].m_name));
        }
        for (size_t i = 0; i < x.n_parameters; i++) {
            const auto &parameter = x.m_parameters[i];
            std::string name = to_lower(parameter.m_name);
            if (!parameters.insert(name).second) {
                trait_error("duplicate generic type parameter '" + name + "'",
                    parameter.loc);
            }
            parameter_members[i].reserve(al, 0);
            if (parameter.n_member_types) {
                parameter_members[i] = resolve_type_set_members(
                    parameter.m_member_types, parameter.n_member_types, name);
                continue;
            }
            bool meta = false, conformance = false;
            for (size_t j = 0; j < parameter.n_traits; j++) {
                std::string trait_name = to_lower(parameter.m_traits[j].m_name);
                if (is_trait_meta_constraint(trait_name)) {
                    meta = true;
                } else if (trait_parameters.count(trait_name)) {
                    conformance = true;
                } else if (all_parameters.count(trait_name)) {
                    trait_error("generic parameter '" + trait_name + "' constrains '" +
                        name + "' but is not an earlier trait parameter: only a "
                        "parameter declared earlier as `AnyTrait :: " + trait_name +
                        "` can be a constraint", parameter.loc);
                }
            }
            if (meta) {
                if (parameter.n_traits != 1 || parameter.m_traits[0].n_bindings) {
                    trait_error("the meta-trait AnyTrait cannot be combined with other "
                        "constraints", parameter.loc);
                }
                trait_parameters.insert(name);
                continue;
            }
            if (conformance) {
                if (parameter.n_traits != 1 || parameter.m_traits[0].n_bindings) {
                    trait_error("a conformance constraint combined with other "
                        "constraints is not implemented yet", parameter.loc);
                }
                conformance_to[i] = to_lower(parameter.m_traits[0].m_name);
                continue;
            }
            // An unconstrained parameter, `{U}` or `{AnyType :: U}`, admits
            // any type: it has no constraint and its arguments no evidence.
            size_t n_traits = constraint_trait_count(parameter);
            for (size_t j = 0; j < parameter.n_traits; j++) {
                std::string trait_name = to_lower(parameter.m_traits[j].m_name);
                if (is_any_type_constraint(trait_name)) continue;
                ASR::symbol_t *symbol = current_scope->resolve_symbol(trait_name);
                // Bare intrinsic keywords remain names in the AST. A visible
                // trait wins; an explicit kind or union takes the type-set path.
                if (!symbol || !ASR::is_a<ASR::Trait_t>(
                        *ASRUtils::symbol_get_past_external(symbol))) {
                    if (auto *member = bare_type_set_member(trait_name, parameter.loc)) {
                        if (n_traits != 1) {
                            trait_error("type-set trait composition is not implemented yet",
                                parameter.loc);
                        }
                        parameter_members[i] = resolve_type_set_members(&member, 1, name);
                        continue;
                    }
                }
                auto *trait = resolve_trait(trait_name, parameter.loc);
                if (trait->m_kind == ASR::trait_kindType::IntrinsicTypeSet &&
                        n_traits != 1) {
                    trait_error("type-set trait composition is not implemented yet",
                        parameter.loc);
                }
                parameter_traits[i].push_back(symbol);
            }
        }
        check_trait_procedure_deferred_types(x, parameters);
        AST::program_unit_t *lowered = lower_trait_procedure(al, x);
        {
            auto saved_trait_parameters = declared_trait_parameter_names;
            declared_trait_parameter_names = trait_parameters;
            try {
                visit_program_unit(*lowered);
            } catch (const SemanticAbort &) {
                declared_trait_parameter_names = saved_trait_parameters;
                throw;
            }
            declared_trait_parameter_names = saved_trait_parameters;
        }
        const char *name = AST::is_a<AST::Function_t>(*lowered)
            ? AST::down_cast<AST::Function_t>(lowered)->m_name
            : AST::down_cast<AST::Subroutine_t>(lowered)->m_name;
        ASR::Template_t *generic = ASR::down_cast<ASR::Template_t>(
            current_scope->get_symbol(to_lower(name)));
        for (size_t i = 0; i < x.n_parameters; i++) {
            const auto &parameter = x.m_parameters[i];
            ASR::symbol_t *type_symbol = generic->m_symtab->get_symbol(
                to_lower(parameter.m_name));
            if (!conformance_to[i].empty()) {
                // `P :: U`: the type bound to U implements the trait bound
                // to P, checked where the generic is instantiated.
                std::string parameter_name = ASRUtils::symbol_name(type_symbol);
                std::string constraint_name = generic->m_symtab->get_unique_name(
                    "__constraint_" + parameter_name);
                generic->m_symtab->add_symbol(constraint_name, ASR::down_cast<ASR::symbol_t>(
                    ASR::make_TraitConstraint_t(al, parameter.loc, generic->m_symtab,
                        s2c(al, constraint_name), type_symbol,
                        generic->m_symtab->get_symbol(conformance_to[i]),
                        nullptr, 0, nullptr, 0, nullptr, 0)));
                continue;
            }
            if (parameter_members[i].size()) {
                std::string name = generic->m_symtab->get_unique_name(
                    "__type_set_" + to_lower(parameter.m_name));
                auto *scope = al.make_new<SymbolTable>(generic->m_symtab);
                auto *trait = ASR::down_cast<ASR::symbol_t>(ASR::make_Trait_t(
                    al, parameter.loc, scope, s2c(al, name), nullptr, 0,
                    ASR::accessType::Private, ASR::trait_kindType::IntrinsicTypeSet,
                    parameter_members[i].p, parameter_members[i].size(), nullptr, 0,
                    nullptr, 0, nullptr));
                generic->m_symtab->add_symbol(name, trait);
                parameter_traits[i].push_back(trait);
            }
            // A generic message of a trait message's own binder would need a
            // requirement nested in a requirement.
            bool generic_messages = !current_scope->asr_owner ||
                !ASR::is_a<ASR::symbol_t>(*current_scope->asr_owner) ||
                !ASR::is_a<ASR::Trait_t>(*ASR::down_cast<ASR::symbol_t>(
                    current_scope->asr_owner));
            auto scope_before = generic->m_symtab->get_scope();
            try {
                auto same_types = resolve_trait_same_types(generic->m_symtab, parameter);
                add_trait_parameter_constraints(generic->m_symtab, type_symbol,
                    parameter_traits[i], parameter.loc, generic_messages, same_types);
            } catch (const SemanticAbort &) {
                erase_failed_instantiation(generic->m_symtab, scope_before);
                // The body cannot be checked without its declared constraints.
                current_scope->erase_symbol(to_lower(name));
                throw;
            }
        }
        check_generic_interface_instances(generic->m_symtab);
        tmp = &generic->base.base;
    }

    // A generic procedure declares its parameters in its parameter list; a
    // DEFERRED TYPE statement of one of them belongs to a templated procedure,
    // which has the TEMPLATE prefix (C1609).
    void check_trait_procedure_deferred_types(const AST::TraitProcedure_t &x,
            const std::set<std::string> &parameters) {
        AST::decl_stmt_t **items = nullptr;
        size_t n_items = 0;
        if (AST::is_a<AST::Function_t>(*x.m_procedure)) {
            auto *function = AST::down_cast<AST::Function_t>(x.m_procedure);
            items = function->m_items;
            n_items = function->n_items;
        } else {
            auto *subroutine = AST::down_cast<AST::Subroutine_t>(x.m_procedure);
            items = subroutine->m_items;
            n_items = subroutine->n_items;
        }
        for (size_t i = 0; i < n_items; i++) {
            if (!AST::is_a<AST::DerivedType_t>(*items[i])) continue;
            auto *type = AST::down_cast<AST::DerivedType_t>(items[i]);
            if (!parameters.count(to_lower(type->m_name))) continue;
            for (size_t j = 0; j < type->n_attrtype; j++) {
                if (AST::is_a<AST::SimpleAttribute_t>(*type->m_attrtype[j]) &&
                        AST::down_cast<AST::SimpleAttribute_t>(type->m_attrtype[j])->m_attr ==
                            AST::simple_attributeType::AttrDeferred) {
                    trait_error("'" + to_lower(type->m_name) + "' is a generic parameter "
                        "of '" + to_lower(program_unit_name(*x.m_procedure)) + "', declared "
                        "by its parameter list; a templated procedure with a deferred type "
                        "declaration needs the TEMPLATE prefix", items[i]->base.loc);
                }
            }
        }
    }

    // The number of traits that constrain `parameter`: `AnyType` is the
    // identity of a trait combination and does not count.
    static size_t constraint_trait_count(const AST::trait_parameter_t &parameter) {
        size_t count = 0;
        for (size_t i = 0; i < parameter.n_traits; i++) {
            if (!is_any_type_constraint(parameter.m_traits[i].m_name)) count++;
        }
        return count;
    }

    ASRUtils::TraitAssociatedTypes resolve_trait_same_types(SymbolTable *scope,
            const AST::trait_parameter_t &parameter) {
        ASRUtils::TraitAssociatedTypes result;
        auto *saved_scope = current_scope;
        current_scope = scope;
        try {
            for (size_t i = 0; i < parameter.n_traits; i++) {
                const auto &spec = parameter.m_traits[i];
                if (!spec.n_bindings) continue;
                if (is_any_type_constraint(spec.m_name)) {
                    trait_error("unknown associated type '" + to_lower(
                        spec.m_bindings[0].m_name) + "' in trait 'anytype'",
                        spec.m_bindings[0].loc);
                }
                auto *trait = resolve_trait(spec.m_name, spec.loc);
                auto hierarchy = checked_trait_hierarchy(*trait, spec.loc);
                std::set<std::string> names;
                for (size_t j = 0; j < spec.n_bindings; j++) {
                    const auto &binding = spec.m_bindings[j];
                    std::string name = to_lower(binding.m_name);
                    if (!names.insert(name).second) {
                        trait_error("duplicate associated type equality '" + name + "'",
                            binding.loc);
                    }
                    ASR::symbol_t *declaration = nullptr;
                    for (auto *parent : hierarchy.traits) {
                        for (auto *associated : ASRUtils::trait_declared_associated_types(*parent)) {
                            if (name != ASRUtils::symbol_name(associated)) continue;
                            if (declaration && declaration != associated) {
                                trait_error("ambiguous associated type '" + name + "'",
                                    binding.loc);
                            }
                            declaration = associated;
                        }
                    }
                    if (!declaration) {
                        trait_error("unknown associated type '" + name + "' in trait '" +
                            to_lower(spec.m_name) + "'", binding.loc);
                    }
                    std::pair<ASR::ttype_t*, ASR::symbol_t*> type;
                    auto *argument = binding.m_type;
                    if (AST::is_a<AST::AttrName_t>(*argument)) {
                        std::string rhs = to_lower(AST::down_cast<AST::AttrName_t>(
                            argument)->m_name);
                        auto *symbol = scope->resolve_symbol(rhs);
                        auto *canonical = symbol ? ASRUtils::symbol_get_past_external(symbol)
                            : nullptr;
                        if (canonical && ASRUtils::is_trait_type_declaration(*canonical)) {
                            type = {ASRUtils::symbol_type(canonical), symbol};
                        } else if (auto *intrinsic = bare_type_set_member(rhs, binding.loc)) {
                            type = generic_type_argument(intrinsic, name, binding.loc);
                        } else {
                            type = generic_type_argument(argument, name, binding.loc);
                        }
                    } else {
                        type = generic_type_argument(argument, name, binding.loc);
                    }
                    auto previous = result.find(declaration);
                    if (previous != result.end() &&
                            !ASRUtils::trait_type_argument_equal(previous->second, type)) {
                        bool dependent = ASR::is_a<ASR::TypeParameter_t>(*type.first) ||
                            ASR::is_a<ASR::TypeParameter_t>(*previous->second.first);
                        trait_error(dependent
                            ? "comparing distinct dependent associated type equalities is "
                                "not implemented yet; use a shared type parameter"
                            : "contradictory associated type equality '" + name + "'",
                            binding.loc);
                    }
                    result[declaration] = type;
                }
            }
        } catch (const SemanticAbort &) {
            current_scope = saved_scope;
            throw;
        }
        current_scope = saved_scope;
        return result;
    }

    // The constraints of one generic type parameter, one per trait.
    // Corresponding messages of its traits share one normalized requirement.
    void add_trait_parameter_constraints(SymbolTable *scope, ASR::symbol_t *type_symbol,
            const std::vector<ASR::symbol_t*> &traits, const Location &loc,
            bool generic_messages, const ASRUtils::TraitAssociatedTypes &same_types = {}) {
        std::string parameter = ASRUtils::symbol_name(type_symbol);
        // The messages of each name and their requirement procedures: one for
        // messages of several traits that correspond, one for each overload.
        std::map<std::string, std::vector<std::pair<ASR::Function_t*, ASR::symbol_t*>>>
            methods;
        // Equal initializer or operator requirements of several traits share
        // one requirement procedure.
        std::vector<std::pair<ASR::symbol_t*, ASR::symbol_t*>> operations;
        for (auto *trait_symbol : traits) {
            auto *trait = ASR::down_cast<ASR::Trait_t>(
                ASRUtils::symbol_get_past_external(trait_symbol));
            std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> associated;
            auto mappings = ASRUtils::trait_associated_parameters(scope, type_symbol);
            for (auto *declaration : ASRUtils::trait_declared_associated_types(*trait)) {
                ASR::symbol_t *placeholder = nullptr;
                auto previous = mappings.find(declaration);
                if (previous != mappings.end()) {
                    placeholder = previous->second;
                } else {
                    std::string name = scope->get_unique_name("__type_" + parameter +
                        "_" + ASRUtils::symbol_name(declaration));
                    // Types are interned, so the placeholder's type is a new
                    // one rather than the declaration's changed in place.
                    auto *declared_type = ASR::down_cast<ASR::TypeParameter_t>(
                        ASRUtils::symbol_type(declaration));
                    auto *type = ASRUtils::TYPE(ASR::make_TypeParameter_t(al,
                        declared_type->base.base.loc, s2c(al, name),
                        declared_type->m_deferred_attr, declared_type->m_is_class));
                    placeholder = ASR::down_cast<ASR::symbol_t>(
                        ASRUtils::make_Variable_t_util(al, loc, scope, s2c(al, name),
                            nullptr, 0, ASR::intentType::In, nullptr, nullptr,
                            ASR::storage_typeType::Default, type, nullptr,
                            ASR::abiType::Source, ASR::accessType::Private,
                            ASR::presenceType::Required, false));
                    scope->add_symbol(name, placeholder);
                    std::string mapping = scope->get_unique_name(
                        "__associated_" + parameter + "_" +
                        ASRUtils::symbol_name(declaration));
                    scope->add_symbol(mapping, ASR::down_cast<ASR::symbol_t>(
                        ASR::make_TraitAssociatedType_t(al, loc, scope,
                            s2c(al, mapping), type_symbol,
                            reference_trait_member(declaration, scope, loc), placeholder)));
                }
                auto bound = same_types.find(declaration);
                associated[ASRUtils::symbol_name(declaration)] = bound != same_types.end()
                    ? bound->second
                    : std::make_pair(ASRUtils::symbol_type(placeholder), placeholder);
            }
            auto hierarchy = checked_trait_hierarchy(*trait, loc);
            Vec<ASR::trait_requirement_t> requirements;
            requirements.reserve(al, hierarchy.members.size());
            for (ASR::symbol_t *member : hierarchy.members) {
                auto *method = ASRUtils::trait_method_function(member);
                auto *message = ASRUtils::trait_method_template(*method);
                if (message && !generic_messages) {
                    trait_error("generic methods in generic type parameter constraints "
                        "are not implemented yet", loc);
                }
                if (message && method->m_return_var &&
                        ASRUtils::trait_associated_type(method->m_return_var)) {
                    trait_error("generic messages returning associated types in generic "
                        "constraints are not implemented yet", loc);
                }
                ASR::symbol_t *procedure = nullptr;
                if (auto *operation = ASRUtils::trait_member_operation(member)) {
                    for (const auto &previous : operations) {
                        if (ASRUtils::same_trait_operation(*operation,
                                *ASRUtils::trait_member_operation(previous.first)) &&
                                ASRUtils::trait_operation_signatures_equal(
                                    *ASRUtils::trait_method_function(previous.first),
                                    *method)) {
                            procedure = previous.second;
                        }
                    }
                    if (!procedure) {
                        procedure = trait_operation_requirement(*method, type_symbol,
                            scope, loc, associated);
                        operations.push_back({member, procedure});
                    }
                } else {
                    auto &known = methods[ASRUtils::trait_message_name(member)];
                    for (const auto &previous : known) {
                        if (combine_trait_messages(*previous.first, *method, loc)) {
                            procedure = previous.second;
                            break;
                        }
                    }
                    if (!procedure) {
                        procedure = message
                            ? create_generic_trait_requirement(*method, *message,
                                type_symbol, scope, loc)
                            : normalize_trait_requirement(method,
                                ASRUtils::symbol_type(type_symbol), parameter, scope, loc,
                                true, associated);
                        known.push_back({method, procedure});
                    }
                }
                ASR::trait_requirement_t requirement;
                requirement.loc = loc;
                requirement.m_member = reference_trait_member(member, scope, loc);
                requirement.m_procedure = procedure;
                requirement.m_evidence = nullptr;
                requirement.n_evidence = 0;
                requirements.push_back(al, requirement);
            }
            std::string constraint_name = scope->get_unique_name("__constraint_" + parameter);
            Vec<ASR::trait_same_type_requirement_t> equalities;
            equalities.reserve(al, same_types.size());
            for (const auto &[declaration, type] : same_types) {
                auto *owner = ASR::down_cast<ASR::Trait_t>(ASRUtils::get_asr_owner(declaration));
                if (std::find(hierarchy.traits.begin(), hierarchy.traits.end(), owner) ==
                        hierarchy.traits.end()) continue;
                ASR::trait_same_type_requirement_t equality;
                equality.loc = loc;
                equality.m_associated_type = reference_trait_member(declaration, scope, loc);
                equality.m_type = type.first;
                equality.m_type_declaration = type.second;
                equalities.push_back(al, equality);
            }
            ASR::symbol_t *constraint = ASR::down_cast<ASR::symbol_t>(
                ASR::make_TraitConstraint_t(al, loc, scope,
                    s2c(al, constraint_name), type_symbol, trait_symbol,
                    requirements.p, requirements.size(), nullptr, 0,
                    equalities.p, equalities.size()));
            scope->add_symbol(constraint_name, constraint);
        }
    }

    // The requirement of a binder for an initializer or operator of its trait:
    // the member's signature, with `itself` the binder and no receiver.
    ASR::symbol_t *trait_operation_requirement(ASR::Function_t &member,
            ASR::symbol_t *type_symbol, SymbolTable *scope, const Location &loc,
            std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> types = {}) {
        types[ASRUtils::trait_itself_name] = {ASRUtils::symbol_type(type_symbol), type_symbol};
        std::map<std::string, ASR::symbol_t*> symbols;
        std::string operation = member.m_name;
        if (!operation.empty() && operation[0] == '~') operation = operation.substr(1);
        std::string name = scope->get_unique_name("__trait_" +
            std::string(ASRUtils::symbol_name(type_symbol)) + "_" + operation);
        size_t n_diagnostics = diag.diagnostics.size();
        auto *requirement = ASRUtils::trait_method_function(instantiate_symbol(al, scope,
            types, symbols, name, &member.base, diag));
        if (!requirement || diag.diagnostics.size() > n_diagnostics) {
            trait_error("cannot construct the generic interface for '" +
                ASRUtils::trait_member_display_name(&member.base) + "'", loc);
        }
        requirement->m_access = ASR::accessType::Private;
        ASRUtils::get_FunctionType(requirement)->m_is_restriction = true;
        return &requirement->base;
    }

    // The requirement for a generic message: a Template nested in the generic
    // procedure. Its fresh binders keep the message's nominal constraints, and
    // its function takes the constrained receiver first. The generic body
    // publishes one specialization of it per tuple of type arguments it uses.
    ASR::symbol_t *create_generic_trait_requirement(ASR::Function_t &method,
            ASR::Template_t &message, ASR::symbol_t *type_symbol, SymbolTable *scope,
            const Location &loc) {
        std::string receiver = ASRUtils::symbol_name(type_symbol);
        std::string name = scope->get_unique_name(
            "__trait_" + receiver + "_" + ASRUtils::trait_message_name(&method.base));
        auto *requirement_scope = al.make_new<SymbolTable>(scope);
        auto *generic = ASR::down_cast2<ASR::Template_t>(ASR::make_Template_t(al, loc,
            requirement_scope, s2c(al, name), nullptr, 0, nullptr, 0));
        scope->add_symbol(name, &generic->base);
        Vec<char*> binders;
        binders.reserve(al, message.n_args);
        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> types;
        for (size_t i = 0; i < message.n_args; i++) {
            auto *original = ASR::down_cast<ASR::Variable_t>(
                message.m_symtab->get_symbol(message.m_args[i]));
            auto *parameter = ASR::down_cast<ASR::TypeParameter_t>(original->m_type);
            // Compiler names cannot capture a binder of the enclosing generic.
            std::string binder = requirement_scope->get_unique_name(
                name + "_" + std::string(message.m_args[i]));
            auto *type = ASRUtils::TYPE(ASR::make_TypeParameter_t(al, loc,
                s2c(al, binder), parameter->m_deferred_attr, parameter->m_is_class));
            auto *declaration = ASR::down_cast<ASR::symbol_t>(
                ASRUtils::make_Variable_t_util(al, loc, requirement_scope,
                    s2c(al, binder), nullptr, 0, original->m_intent, nullptr, nullptr,
                    original->m_storage, type, nullptr, original->m_abi,
                    original->m_access, original->m_presence, original->m_value_attr));
            requirement_scope->add_symbol(binder, declaration);
            binders.push_back(al, s2c(al, binder));
            types[message.m_args[i]] = {type, declaration};
        }
        generic->m_args = binders.p;
        generic->n_args = binders.size();
        for (size_t i = 0; i < message.n_args; i++) {
            auto *original = message.m_symtab->get_symbol(message.m_args[i]);
            std::vector<ASR::symbol_t*> traits;
            for (const auto &entry : message.m_symtab->get_scope()) {
                if (!ASR::is_a<ASR::TraitConstraint_t>(*entry.second)) continue;
                auto *constraint = ASR::down_cast<ASR::TraitConstraint_t>(entry.second);
                if (ASRUtils::symbol_get_past_external(constraint->m_parameter) != original) {
                    continue;
                }
                if (auto *binder = ASRUtils::conformance_constraint_binder(*constraint)) {
                    // `P :: U` between the requirement's own binders.
                    std::string constraint_name = requirement_scope->get_unique_name(
                        "__constraint_" + std::string(generic->m_args[i]));
                    requirement_scope->add_symbol(constraint_name, ASR::down_cast<ASR::symbol_t>(
                        ASR::make_TraitConstraint_t(al, loc, requirement_scope,
                            s2c(al, constraint_name),
                            requirement_scope->get_symbol(generic->m_args[i]),
                            types.at(ASRUtils::symbol_name(binder)).second,
                            nullptr, 0, nullptr, 0, nullptr, 0)));
                    continue;
                }
                auto *trait = ASR::down_cast<ASR::Trait_t>(
                    ASRUtils::symbol_get_past_external(constraint->m_trait));
                if (ASRUtils::get_asr_owner(&trait->base) == &message.base) {
                    // An inline type set belongs to its generic.
                    std::string set_name = requirement_scope->get_unique_name(
                        "__type_set_" + std::string(generic->m_args[i]));
                    Vec<ASR::ttype_t*> members;
                    members.reserve(al, trait->n_member_types);
                    for (size_t j = 0; j < trait->n_member_types; j++) {
                        members.push_back(al, ASRUtils::duplicate_type(al,
                            trait->m_member_types[j]));
                    }
                    auto *copy = ASR::down_cast<ASR::symbol_t>(ASR::make_Trait_t(al, loc,
                        al.make_new<SymbolTable>(requirement_scope), s2c(al, set_name),
                        nullptr, 0, ASR::accessType::Private, trait->m_kind,
                        members.p, members.size(), nullptr, 0, nullptr, 0, nullptr));
                    requirement_scope->add_symbol(set_name, copy);
                    traits.push_back(copy);
                } else {
                    auto *reference = make_operator_proc_visible(
                        constraint->m_trait, "trait", requirement_scope);
                    ASRUtils::insert_module_dependency(reference, al,
                        current_module_dependencies);
                    traits.push_back(reference);
                }
            }
            add_trait_parameter_constraints(requirement_scope,
                requirement_scope->get_symbol(generic->m_args[i]), traits, loc, false);
        }
        std::map<std::string, ASR::symbol_t*> symbols;
        std::string copy_name = requirement_scope->get_unique_name("__message");
        size_t n_diagnostics = diag.diagnostics.size();
        auto *copy = ASRUtils::trait_method_function(instantiate_symbol(al,
            requirement_scope, types, symbols, copy_name, &method.base, diag));
        if (!copy || diag.diagnostics.size() > n_diagnostics) {
            trait_error("cannot construct the generic interface for '" +
                std::string(method.m_name) + "'", loc);
        }
        // The copied binder declarations record each specialization's type
        // arguments under the requirement's own binder names.
        for (size_t i = 0; i < message.n_args; i++) {
            std::string binder = generic->m_args[i];
            ASR::symbol_t *declaration = copy->m_symtab->get_symbol(message.m_args[i]);
            if (declaration) {
                LCOMPILERS_ASSERT(ASR::is_a<ASR::Variable_t>(*declaration));
                copy->m_symtab->erase_symbol(message.m_args[i]);
                ASR::down_cast<ASR::Variable_t>(declaration)->m_name = s2c(al, binder);
            } else {
                declaration = ASR::down_cast<ASR::symbol_t>(
                    ASRUtils::make_Variable_t_util(al, loc, copy->m_symtab,
                        s2c(al, binder), nullptr, 0, ASR::intentType::In, nullptr,
                        nullptr, ASR::storage_typeType::Default,
                        ASRUtils::duplicate_type(al, types[message.m_args[i]].first),
                        nullptr, ASR::abiType::Source, ASR::accessType::Public,
                        ASR::presenceType::Required, false));
            }
            copy->m_symtab->add_symbol(binder, declaration);
        }
        auto *procedure = ASR::down_cast<ASR::Function_t>(normalize_trait_requirement(
            copy, ASRUtils::symbol_type(type_symbol), receiver, requirement_scope, loc, true));
        requirement_scope->erase_symbol(copy_name);
        requirement_scope->erase_symbol(procedure->m_name);
        procedure->m_name = generic->m_name;
        requirement_scope->add_symbol(name, &procedure->base);
        return &generic->base;
    }

    void visit_Implements(const AST::Implements_t &x) {
        warn_traits_extension(x.base.base.loc);
        if (scoping_unit_kind != ScopingUnitKind::Module
                && scoping_unit_kind != ScopingUnitKind::Program) {
            trait_error("an implements block must appear in a module or main program",
                x.base.base.loc);
        }
        if (x.n_traits == 0) check_inherent_implements(x);
        // Initializers of a type declared in this unit overload its
        // constructor, as in its definition. A generic type binds them with
        // its package.
        if (AST::is_a<AST::AttrType_t>(*x.m_implementing_type) &&
                AST::down_cast<AST::AttrType_t>(x.m_implementing_type)->m_name) {
            pending_implements_initializers.push_back({current_scope, to_lower(
                AST::down_cast<AST::AttrType_t>(x.m_implementing_type)->m_name), &x});
            implements_statement_types.insert({current_scope, to_lower(
                AST::down_cast<AST::AttrType_t>(x.m_implementing_type)->m_name)});
        }
        if (x.n_traits == 0) {
            pending_inherent_implements[current_scope].push_back(&x);
        } else {
            pending_trait_implementations[current_scope].push_back(&x);
        }
        tmp = nullptr;
    }

    // An implements statement without traits binds initializers and ordinary
    // methods to a derived type. It acknowledges no trait, so it has no
    // requirement for a static or operator binding to implement.
    void check_inherent_implements(const AST::Implements_t &x) {
        AST::decl_attribute_t *type = x.m_implementing_type;
        if (!AST::is_a<AST::AttrGenericTypeParams_t>(*type) &&
                (!AST::is_a<AST::AttrType_t>(*type) ||
                AST::down_cast<AST::AttrType_t>(type)->m_type != AST::decl_typeType::TypeType ||
                !AST::down_cast<AST::AttrType_t>(type)->m_name)) {
            trait_error("an implements statement without traits for an intrinsic type "
                "is not implemented yet", type->base.loc);
        }
        for (size_t i = 0; i < x.n_procedures; i++) {
            AST::procedure_decl_t *procedure = x.m_procedures[i];
            if (AST::is_a<AST::InitialProcedure_t>(*procedure) ||
                    AST::is_a<AST::FinalName_t>(*procedure)) continue;
            if (is_type_generic_binding(*procedure)) {
                check_implements_generic_binding(x, *procedure);
                continue;
            }
            if (AST::is_a<AST::OperatorProcedure_t>(*procedure)) {
                trait_error("operator bindings in an implements statement without traits "
                    "are not implemented yet", procedure->base.loc);
            }
            if (!AST::is_a<AST::DerivedTypeProc_t>(*procedure)) {
                trait_error("this binding form in an implements statement without traits "
                    "is not implemented yet", procedure->base.loc);
            }
            auto *declaration = AST::down_cast<AST::DerivedTypeProc_t>(procedure);
            for (size_t j = 0; j < declaration->n_attr; j++) {
                AST::decl_attribute_t *attribute = declaration->m_attr[j];
                if (AST::is_a<AST::AttrPass_t>(*attribute)) continue;
                if (AST::is_a<AST::SimpleAttribute_t>(*attribute)) {
                    auto attr = AST::down_cast<AST::SimpleAttribute_t>(attribute)->m_attr;
                    if (attr == AST::simple_attributeType::AttrNoPass ||
                            attr == AST::simple_attributeType::AttrPublic ||
                            attr == AST::simple_attributeType::AttrPrivate) continue;
                    if (attr == AST::simple_attributeType::AttrDeferred) {
                        trait_error("an implements statement cannot declare deferred "
                            "bindings", attribute->base.loc);
                    }
                    if (attr == AST::simple_attributeType::AttrStatic) {
                        trait_error("static bindings in an implements statement without "
                            "traits are not implemented yet", attribute->base.loc);
                    }
                }
                trait_error("this binding attribute in an implements statement without "
                    "traits is not implemented yet", attribute->base.loc);
            }
            if (declaration->m_name) {
                trait_error("an implements statement cannot declare deferred bindings",
                    procedure->base.loc);
            }
        }
    }

    // A GENERIC binding (a generic name, operator, assignment or defined
    // input/output) as in the type-bound procedure part of a type.
    static bool is_type_generic_binding(const AST::procedure_decl_t &x) {
        return AST::is_a<AST::GenericName_t>(x) || AST::is_a<AST::GenericOperator_t>(x) ||
            AST::is_a<AST::GenericDefinedOperator_t>(x) ||
            AST::is_a<AST::GenericAssignment_t>(x) || AST::is_a<AST::GenericWrite_t>(x) ||
            AST::is_a<AST::GenericRead_t>(x);
    }

    void check_implements_generic_binding(const AST::Implements_t &x,
            const AST::procedure_decl_t &binding) {
        if (AST::is_a<AST::AttrGenericTypeParams_t>(*x.m_implementing_type)) {
            trait_error("generic bindings of a generic type in an implements statement "
                "are not implemented yet", binding.base.loc);
        }
    }

    // The names of the messages of the traits that `x` adopts.
    std::set<std::string> implements_trait_messages(const AST::Implements_t &x) {
        std::set<std::string> trait_messages;
        std::set<ASR::Trait_t*> visited_traits;
        std::function<void(ASR::Trait_t*)> collect_messages = [&](ASR::Trait_t *trait) {
            if (!trait || !visited_traits.insert(trait).second) return;
            for (const auto &entry : trait->m_symtab->get_scope()) {
                if (ASR::is_a<ASR::Function_t>(*entry.second) ||
                        ASR::is_a<ASR::Template_t>(*entry.second)) {
                    trait_messages.insert(ASRUtils::trait_message_name(entry.second));
                }
            }
            for (size_t k = 0; k < trait->n_parents; k++) {
                ASR::symbol_t *p = ASRUtils::symbol_get_past_external(trait->m_parents[k]);
                if (p && ASR::is_a<ASR::Trait_t>(*p)) {
                    collect_messages(ASR::down_cast<ASR::Trait_t>(p));
                }
            }
        };
        for (size_t i = 0; i < x.n_traits; i++) {
            ASR::symbol_t *tsym = current_scope->resolve_symbol(to_lower(x.m_traits[i]));
            ASR::symbol_t *tdecl = tsym ? ASRUtils::symbol_get_past_external(tsym) : nullptr;
            if (tdecl && ASR::is_a<ASR::Trait_t>(*tdecl)) {
                collect_messages(ASR::down_cast<ASR::Trait_t>(tdecl));
            }
        }
        return trait_messages;
    }

    // The concrete derived type that `x` targets when this unit declares it,
    // or nullptr.
    ASR::Struct_t *local_implements_type(const AST::Implements_t &x) {
        std::string name = generic_implements_target(x);
        if (name.empty()) return nullptr;
        ASR::symbol_t *symbol = current_scope->resolve_symbol(name);
        ASR::symbol_t *decl = symbol ? ASRUtils::symbol_get_past_external(symbol) : nullptr;
        if (!decl || !ASR::is_a<ASR::Struct_t>(*decl) || symbol != decl ||
                ASRUtils::symbol_parent_symtab(decl) != current_scope ||
                ASR::down_cast<ASR::Struct_t>(decl)->m_is_abstract) {
            return nullptr;
        }
        return ASR::down_cast<ASR::Struct_t>(decl);
    }

    // A FINAL statement of an implements statement adds final subroutines to
    // its type, as in the type's definition.
    void bind_implements_final(ASR::Struct_t &structure, const AST::FinalName_t &x) {
        std::string name = to_lower(x.m_name);
        Vec<char*> names;
        names.reserve(al, structure.n_member_functions + 1);
        for (size_t i = 0; i < structure.n_member_functions; i++) {
            if (name == structure.m_member_functions[i]) {
                trait_error("duplicate final subroutine '" + name + "' for type '" +
                    std::string(structure.m_name) + "'", x.base.base.loc);
            }
            names.push_back(al, structure.m_member_functions[i]);
        }
        names.push_back(al, s2c(al, name));
        structure.m_member_functions = names.p;
        structure.n_member_functions = names.size();
    }

    // The bindings of a trait implementation `x` that are bindings of its
    // type, as in the type's definition, rather than witnesses of messages:
    // FINAL statements, GENERIC bindings, and the procedure bindings whose
    // names are all specifics of its GENERIC bindings and none a message of
    // the adopted traits. They need a concrete type that this unit declares.
    bool is_implements_type_binding(const AST::Implements_t &x,
            const AST::procedure_decl_t &binding) {
        if (AST::is_a<AST::FinalName_t>(binding) || AST::is_a<AST::GenericName_t>(binding)) {
            return true;
        }
        if (!AST::is_a<AST::DerivedTypeProc_t>(binding)) return false;
        auto &declaration = *AST::down_cast<AST::DerivedTypeProc_t>(&binding);
        if (declaration.m_name || declaration.n_symbols == 0) return false;
        std::set<std::string> specifics;
        for (size_t i = 0; i < x.n_procedures; i++) {
            if (!AST::is_a<AST::GenericName_t>(*x.m_procedures[i])) continue;
            auto *generic = AST::down_cast<AST::GenericName_t>(x.m_procedures[i]);
            for (size_t j = 0; j < generic->n_names; j++) {
                specifics.insert(to_lower(generic->m_names[j]));
            }
        }
        if (specifics.empty()) return false;
        std::set<std::string> messages = implements_trait_messages(x);
        for (size_t j = 0; j < declaration.n_symbols; j++) {
            auto *use_symbol = AST::down_cast<AST::UseSymbol_t>(declaration.m_symbols[j]);
            std::string name = to_lower(use_symbol->m_local_rename
                ? use_symbol->m_local_rename : use_symbol->m_remote_sym);
            if (!specifics.count(name) || messages.count(name)) return false;
        }
        return true;
    }

    // Binds the type bindings (is_implements_type_binding) of the trait
    // implementation `x` to its type.
    void bind_implements_type_bindings(const AST::Implements_t &x) {
        ASR::Struct_t *structure = nullptr;
        std::set<std::string> messages;
        bool has_messages = false;
        std::string enclosing = dt_name;
        for (size_t i = 0; i < x.n_procedures; i++) {
            AST::procedure_decl_t *binding = x.m_procedures[i];
            if (!is_implements_type_binding(x, *binding)) continue;
            if (!structure) {
                structure = local_implements_type(x);
                if (!structure) {
                    trait_error("final and generic bindings in an implements statement "
                        "require a concrete derived type declared in the same unit",
                        binding->base.loc);
                }
                dt_name = structure->m_name;
            }
            if (AST::is_a<AST::FinalName_t>(*binding)) {
                bind_implements_final(*structure, *AST::down_cast<AST::FinalName_t>(binding));
                continue;
            }
            if (AST::is_a<AST::GenericName_t>(*binding)) {
                check_implements_generic_binding(x, *binding);
                if (!has_messages) {
                    messages = implements_trait_messages(x);
                    has_messages = true;
                }
                auto *generic = AST::down_cast<AST::GenericName_t>(binding);
                if (!messages.count(to_lower(generic->m_name))) {
                    trait_error("binding methods outside the adopted traits is not "
                        "implemented yet", binding->base.loc);
                }
                visit_GenericName(*generic);
                continue;
            }
            auto *declaration = AST::down_cast<AST::DerivedTypeProc_t>(binding);
            std::string name = structure->m_name;
            for (size_t j = 0; j < declaration->n_symbols; j++) {
                auto *use_symbol = AST::down_cast<AST::UseSymbol_t>(declaration->m_symbols[j]);
                std::string binding_name = to_lower(use_symbol->m_local_rename
                    ? use_symbol->m_local_rename : use_symbol->m_remote_sym);
                auto bindings = class_procedures.find(name);
                if (bindings != class_procedures.end() &&
                        bindings->second.count(binding_name)) {
                    trait_error("duplicate binding '" + binding_name + "' for type '" +
                        name + "'", binding->base.loc);
                }
            }
            visit_DerivedTypeProc(*declaration);
        }
        dt_name = enclosing;
    }

    // Each implements statement without traits of this unit binds its
    // procedures to its type as the type's definition would: its initializers
    // overload the constructor (register_implements_initializers) and its
    // methods become type-bound procedures (add_class_procedures). It
    // establishes no conformance; a trait is implemented only where it is
    // acknowledged. Called once the declarations of the unit are complete, so
    // that the statement can precede the type.
    // A private procedure binding in an `implements T :: MyType` block hosted
    // in the same unit as the concrete derived type `MyType` is a private
    // inherent helper method of `MyType`, provided none of its binding names
    // matches a message of the adopted traits (trait witnesses must be public).
    bool is_local_private_implements_helper(const AST::Implements_t &x,
            const AST::DerivedTypeProc_t &declaration, std::string *target_name = nullptr) {
        if (declaration.m_name || declaration.n_symbols == 0) return false;
        bool has_private = false;
        for (size_t j = 0; j < declaration.n_attr; j++) {
            AST::decl_attribute_t *attribute = declaration.m_attr[j];
            if (AST::is_a<AST::AttrPass_t>(*attribute)) continue;
            if (AST::is_a<AST::SimpleAttribute_t>(*attribute)) {
                auto attr = AST::down_cast<AST::SimpleAttribute_t>(attribute)->m_attr;
                if (attr == AST::simple_attributeType::AttrNoPass) continue;
                if (attr == AST::simple_attributeType::AttrPrivate) {
                    has_private = true;
                    continue;
                }
            }
            return false;
        }
        if (!has_private) return false;
        if (!AST::is_a<AST::AttrType_t>(*x.m_implementing_type)) return false;
        auto *attr_type = AST::down_cast<AST::AttrType_t>(x.m_implementing_type);
        if (attr_type->m_type != AST::decl_typeType::TypeType || !attr_type->m_name) {
            return false;
        }
        std::string name = to_lower(attr_type->m_name);
        ASR::symbol_t *symbol = current_scope->resolve_symbol(name);
        ASR::symbol_t *decl = symbol ? ASRUtils::symbol_get_past_external(symbol) : nullptr;
        if (!decl || !ASR::is_a<ASR::Struct_t>(*decl) || symbol != decl ||
                ASRUtils::symbol_parent_symtab(decl) != current_scope ||
                ASR::down_cast<ASR::Struct_t>(decl)->m_is_abstract) {
            return false;
        }
        std::set<std::string> trait_messages = implements_trait_messages(x);
        for (size_t j = 0; j < declaration.n_symbols; j++) {
            auto *use_symbol = AST::down_cast<AST::UseSymbol_t>(declaration.m_symbols[j]);
            std::string binding_name = to_lower(use_symbol->m_local_rename
                ? use_symbol->m_local_rename : use_symbol->m_remote_sym);
            if (trait_messages.count(binding_name)) return false;
        }
        if (target_name) *target_name = name;
        return true;
    }

    void bind_inherent_implements() {
        auto found = pending_inherent_implements.find(current_scope);
        if (found != pending_inherent_implements.end()) {
            auto pending = std::move(found->second);
            pending_inherent_implements.erase(found);
            for (const AST::Implements_t *implementation : pending) {
                try {
                    bind_inherent_implements(*implementation);
                } catch (const SemanticAbort &) {
                    if (!compiler_options.continue_compilation) throw;
                }
            }
        }
        auto trait_impls = pending_trait_implementations.find(current_scope);
        if (trait_impls != pending_trait_implementations.end()) {
            for (const AST::Implements_t *implementation : trait_impls->second) {
                std::string enclosing = dt_name;
                try {
                    bind_implements_type_bindings(*implementation);
                    for (size_t i = 0; i < implementation->n_procedures; i++) {
                        if (!AST::is_a<AST::DerivedTypeProc_t>(*implementation->m_procedures[i])) continue;
                        auto *binding = AST::down_cast<AST::DerivedTypeProc_t>(implementation->m_procedures[i]);
                        std::string name;
                        if (!is_local_private_implements_helper(*implementation, *binding, &name)) continue;
                        for (size_t j = 0; j < binding->n_symbols; j++) {
                            auto *use_symbol = AST::down_cast<AST::UseSymbol_t>(binding->m_symbols[j]);
                            std::string binding_name = to_lower(use_symbol->m_local_rename
                                ? use_symbol->m_local_rename : use_symbol->m_remote_sym);
                            auto bindings = class_procedures.find(name);
                            if (bindings != class_procedures.end() &&
                                    bindings->second.count(binding_name)) {
                                trait_error("duplicate binding '" + binding_name + "' for type '" +
                                    name + "'", binding->base.base.loc);
                            }
                        }
                        dt_name = name;
                        visit_DerivedTypeProc(*binding);
                    }
                } catch (const SemanticAbort &) {
                    dt_name = enclosing;
                    if (!compiler_options.continue_compilation) throw;
                }
                dt_name = enclosing;
            }
        }
    }

    void bind_inherent_implements(const AST::Implements_t &x) {
        const Location &loc = x.m_implementing_type->base.loc;
        std::string name = generic_implements_target(x);
        ASR::symbol_t *symbol = current_scope->resolve_symbol(name);
        ASR::symbol_t *declaration = symbol ? ASRUtils::symbol_get_past_external(symbol) : nullptr;
        if (!declaration || !ASR::is_a<ASR::Struct_t>(*declaration)) {
            if (!symbol && bare_type_set_member(name, loc)) {
                trait_error("an implements statement without traits for an intrinsic "
                    "type is not implemented yet", loc);
            }
            trait_error("implements requires a concrete derived or intrinsic type", loc);
        }
        if (symbol != declaration || ASRUtils::symbol_parent_symtab(declaration) != current_scope) {
            trait_error("binding procedures to type '" + name + "' outside the unit "
                "that declares it is not implemented yet", loc);
        }
        if (ASR::down_cast<ASR::Struct_t>(declaration)->m_is_abstract) {
            trait_error("an implements block cannot target an abstract type",
                x.base.base.loc);
        }
        std::string enclosing = dt_name;
        dt_name = name;
        try {
            for (size_t i = 0; i < x.n_procedures; i++) {
                if (AST::is_a<AST::FinalName_t>(*x.m_procedures[i])) {
                    bind_implements_final(*ASR::down_cast<ASR::Struct_t>(declaration),
                        *AST::down_cast<AST::FinalName_t>(x.m_procedures[i]));
                    continue;
                }
                if (is_type_generic_binding(*x.m_procedures[i])) {
                    visit_procedure_decl(*x.m_procedures[i]);
                    continue;
                }
                if (!AST::is_a<AST::DerivedTypeProc_t>(*x.m_procedures[i])) continue;
                auto *binding = AST::down_cast<AST::DerivedTypeProc_t>(x.m_procedures[i]);
                for (size_t j = 0; j < binding->n_symbols; j++) {
                    auto *use_symbol = AST::down_cast<AST::UseSymbol_t>(binding->m_symbols[j]);
                    std::string binding_name = to_lower(use_symbol->m_local_rename
                        ? use_symbol->m_local_rename : use_symbol->m_remote_sym);
                    auto bindings = class_procedures.find(name);
                    if (bindings != class_procedures.end() &&
                            bindings->second.count(binding_name)) {
                        trait_error("duplicate binding '" + binding_name + "' for type '" +
                            name + "'", binding->base.base.loc);
                    }
                }
                visit_DerivedTypeProc(*binding);
            }
        } catch (const SemanticAbort &) {
            dt_name = enclosing;
            throw;
        }
        dt_name = enclosing;
    }

    // The associated types a conformance infers, and the message whose
    // binding first used each.
    struct TraitAssociatedInference {
        ASRUtils::TraitAssociatedTypes types;
        std::map<ASR::symbol_t*, std::string> messages;
    };

    // `requirement` and `procedure` declare the dummy or result `required`
    // and `actual`: whether their types agree, binding an associated type of
    // the trait to the actual's type at its first use.
    bool trait_binding_types_equal(ASR::expr_t *required, ASR::expr_t *actual,
            const std::map<ASR::symbol_t*, ASR::symbol_t*> &parameters,
            const ASR::Function_t &requirement, const ASR::trait_binding_t &binding,
            TraitAssociatedInference &associated, const Location &loc) {
        ASR::symbol_t *declaration = ASRUtils::trait_associated_type(required);
        if (!declaration) return ASRUtils::trait_types_equal(required, actual, parameters);
        auto *procedure = ASRUtils::trait_method_function(binding.m_procedure);
        if (procedure && ASRUtils::trait_method_binder_type(*procedure, actual)) {
            auto *trait = ASR::down_cast<ASR::Trait_t>(ASRUtils::get_asr_owner(declaration));
            trait_error("associated type '" + std::string(ASRUtils::symbol_name(declaration))
                + "' of trait '" + trait->m_name + "' cannot be bound to " +
                ASRUtils::type_to_str_with_kind(ASRUtils::expr_type(actual), actual) +
                ", a type parameter of the generic procedure '" + procedure->m_name +
                "': it is one type for each implementation", loc);
        }
        auto previous = associated.types.find(declaration);
        bool bound = previous != associated.types.end();
        auto earlier = bound ? previous->second
            : std::pair<ASR::ttype_t*, ASR::symbol_t*>(nullptr, nullptr);
        if (ASRUtils::trait_types_equal(required, actual, parameters, associated.types)) {
            if (!bound) {
                auto type = associated.types.at(declaration);
                int64_t length;
                if (ASR::is_a<ASR::String_t>(*type.first) &&
                        !ASRUtils::constant_string_length(type.first, length)) {
                    trait_error("associated type '" + std::string(ASRUtils::symbol_name(
                        declaration)) + "' cannot be inferred as a character type "
                        "without a constant length from '" +
                        ASRUtils::symbol_name(binding.m_procedure) + "'", loc);
                }
                associated.messages[declaration] = requirement.m_name;
            }
            return true;
        }
        auto type = ASRUtils::trait_associated_actual(actual);
        if (bound && type.first && !ASRUtils::trait_type_argument_equal(earlier, type)) {
            auto *trait = ASR::down_cast<ASR::Trait_t>(ASRUtils::get_asr_owner(declaration));
            trait_error("associated type '" + std::string(ASRUtils::symbol_name(declaration))
                + "' of trait '" + trait->m_name + "' is bound to " +
                ASRUtils::type_to_str_fortran_symbol(earlier.first, earlier.second, true) +
                " by '" + associated.messages.at(declaration) + "' and to " +
                ASRUtils::type_to_str_fortran_symbol(type.first, type.second, true) +
                " by '" + requirement.m_name + "'", loc);
        }
        return false;
    }

    void check_trait_binding(ASR::Function_t *requirement,
            ASR::Function_t *procedure, ASR::symbol_t *implementing_type,
            ASR::trait_binding_t &binding, const Location &loc,
            TraitAssociatedInference &associated,
            ASR::ttype_t *intrinsic_type = nullptr) {
        size_t receiver = procedure->n_args;
        std::string required_name = ASRUtils::trait_message_name(&requirement->base);
        // A message with an explicit receiver is implemented by a
        // passed-object procedure whose receiver matches its position, name,
        // intent, and attributes; a message without one by a procedure without
        // a passed object.
        size_t required_receiver_idx = ASRUtils::trait_message_receiver(*requirement);
        ASR::Variable_t *required_receiver = required_receiver_idx < requirement->n_args
            ? ASRUtils::EXPR2VAR(requirement->m_args[required_receiver_idx]) : nullptr;
        if (required_receiver && binding.m_is_nopass) {
            trait_error("trait message '" + required_name +
                "' has the receiver '" + required_receiver->m_name + "', so its "
                "binding must have a passed-object argument, not nopass or static", loc);
        }
        if (!required_receiver && !binding.m_is_nopass) {
            trait_error("trait message '" + required_name +
                "' has no receiver, so its binding must be nopass; a receiver is "
                "declared in the message as `pass :: object`", loc);
        }
        if (!binding.m_is_nopass) {
            if (!binding.m_self_argument && procedure->n_args > 0) {
                binding.m_self_argument = ASRUtils::EXPR2VAR(procedure->m_args[0])->m_name;
            }
            for (size_t i = 0; binding.m_self_argument && i < procedure->n_args; i++) {
                if (std::string(ASRUtils::EXPR2VAR(procedure->m_args[i])->m_name)
                        == binding.m_self_argument) receiver = i;
            }
            if (receiver == procedure->n_args) {
                trait_error("trait implementation has no matching passed-object argument", loc);
            }
            ASR::Variable_t *self = ASRUtils::EXPR2VAR(procedure->m_args[receiver]);
            if (receiver != required_receiver_idx) {
                trait_error("passed-object argument '" + std::string(self->m_name) +
                    "' of '" + procedure->m_name + "' is at position " +
                    std::to_string(receiver + 1) + ", but trait message '" +
                    required_name + "' declares its receiver '" +
                    required_receiver->m_name + "' at position " +
                    std::to_string(required_receiver_idx + 1), loc);
            }
            if (to_lower(self->m_name) != to_lower(required_receiver->m_name)) {
                trait_error("passed-object argument '" + std::string(self->m_name) +
                    "' of '" + procedure->m_name + "' does not match the receiver name '" +
                    required_receiver->m_name + "' of trait message '" +
                    required_name + "'", loc);
            }
            ASR::symbol_t *expected_type =
                ASRUtils::symbol_get_past_external(implementing_type);
            if (!ASRUtils::trait_receiver_type_matches(*self, expected_type, intrinsic_type)) {
                if (expected_type && ASR::is_a<ASR::Struct_t>(*expected_type) &&
                        self->m_type_declaration &&
                        ASRUtils::symbol_get_past_external(self->m_type_declaration) == expected_type) {
                    auto *concrete_struct = ASR::down_cast<ASR::Struct_t>(expected_type);
                    bool inextensible = concrete_struct->m_is_sealed ||
                        concrete_struct->m_is_sequence ||
                        concrete_struct->m_abi == ASR::abiType::BindC;
                    if (!inextensible && !ASRUtils::is_class_type(self->m_type)) {
                        trait_error("passed-object argument '" + std::string(self->m_name) +
                            "' of extensible type '" + concrete_struct->m_name +
                            "' must be polymorphic (class(" + concrete_struct->m_name + "))", loc);
                    }
                    if (inextensible && ASRUtils::is_class_type(self->m_type)) {
                        trait_error("passed-object argument '" + std::string(self->m_name) +
                            "' of inextensible type '" + concrete_struct->m_name +
                            "' must be non-polymorphic (type(" + concrete_struct->m_name + "))", loc);
                    }
                }
                trait_error("passed-object argument must have the implementing type", loc);
            }
            if (ASRUtils::is_pointer(self->m_type) || ASRUtils::is_allocatable(self->m_type)) {
                trait_error("trait receivers cannot be pointer or allocatable", loc);
            }
            if (self->m_intent != required_receiver->m_intent) {
                trait_error("the passed-object argument '" + std::string(self->m_name) +
                    "' of '" + procedure->m_name + "' has " +
                    ASRUtils::trait_intent_spelling(self->m_intent) + ", but trait message '" +
                    required_name + "' declares its receiver '" +
                    required_receiver->m_name + "' with " +
                    ASRUtils::trait_intent_spelling(required_receiver->m_intent), loc);
            }
            if (required_receiver->m_target_attr != self->m_target_attr) {
                if (required_receiver->m_target_attr) {
                    trait_error("the passed-object argument '" + std::string(self->m_name) +
                        "' of '" + procedure->m_name + "' must have the target attribute "
                        "of the receiver '" + required_receiver->m_name +
                        "' of trait message '" + required_name + "'", loc);
                } else {
                    trait_error("the passed-object argument '" + std::string(self->m_name) +
                        "' of '" + procedure->m_name + "' must not have the target attribute "
                        "because the receiver '" + required_receiver->m_name +
                        "' of trait message '" + required_name + "' does not have it", loc);
                }
            }
            if (self->m_value_attr != required_receiver->m_value_attr ||
                    self->m_presence != required_receiver->m_presence ||
                    self->m_is_volatile != required_receiver->m_is_volatile ||
                    self->m_is_asynchronous != required_receiver->m_is_asynchronous ||
                    self->m_contiguous_attr != required_receiver->m_contiguous_attr ||
                    self->n_codims != required_receiver->n_codims) {
                trait_error("the attributes of passed-object argument '" +
                    std::string(self->m_name) + "' of '" + procedure->m_name +
                    "' do not match the receiver '" + required_receiver->m_name +
                    "' of trait message '" + required_name + "'", loc);
            }
        }
        std::vector<size_t> required_args = ASRUtils::trait_compared_arguments(*requirement);
        size_t expected_args = required_args.size() + (binding.m_is_nopass ? 0 : 1);
        if (procedure->n_args != expected_args) {
            trait_error("argument count does not match trait method '" +
                required_name + "'", loc);
        }
        std::map<ASR::symbol_t*, ASR::symbol_t*> parameters;
        auto generic_mismatch = ASRUtils::trait_generic_correspondence(
            *requirement, *procedure, parameters);
        if (!generic_mismatch.empty()) {
            trait_error("generic contract does not match trait method '" +
                required_name + "': " + generic_mismatch, loc);
        }
        for (size_t i = 0, j = 0; i < procedure->n_args; i++) {
            if (i == receiver) continue;
            parameters.emplace(&ASRUtils::EXPR2VAR(
                    requirement->m_args[required_args[j++]])->base,
                &ASRUtils::EXPR2VAR(procedure->m_args[i])->base);
        }
        for (size_t i = 0, j = 0; i < procedure->n_args; i++) {
            if (i == receiver) continue;
            ASR::expr_t *required_arg = requirement->m_args[required_args[j]];
            ASR::Variable_t *actual = ASRUtils::EXPR2VAR(procedure->m_args[i]);
            ASR::Variable_t *required = ASRUtils::EXPR2VAR(required_arg);
            if (to_lower(actual->m_name) != to_lower(required->m_name)) {
                trait_error("argument '" + std::string(actual->m_name)
                    + "' of '" + procedure->m_name
                    + "' does not match the name '" + std::string(required->m_name)
                    + "' of the corresponding argument of trait method '"
                    + required_name + "'", loc);
            }
            int required_rank = ASRUtils::extract_n_dims_from_ttype(required->m_type);
            int actual_rank = ASRUtils::extract_n_dims_from_ttype(actual->m_type);
            if (required_rank != actual_rank) {
                trait_error("rank of argument '" + std::string(required->m_name)
                    + "' does not match trait method '" + required_name
                    + "': expected rank " + std::to_string(required_rank)
                    + ", got rank " + std::to_string(actual_rank), loc);
            }
            if (!trait_binding_types_equal(required_arg, procedure->m_args[i],
                    parameters, *requirement, binding, associated, loc)) {
                trait_error("argument '" + std::string(required->m_name)
                    + "' does not match trait method '" + required_name
                    + "': expected " + trait_argument_type_spelling(*required, required_arg)
                    + ", got " + trait_argument_type_spelling(*actual,
                        procedure->m_args[i]), loc);
            }
            if (required->m_intent != actual->m_intent
                    || required->m_presence != actual->m_presence
                    || required->m_value_attr != actual->m_value_attr) {
                trait_error("intent, optionality or value attribute of argument '"
                    + std::string(required->m_name) + "' does not match trait method '"
                    + required_name + "'", loc);
            }
            if (required->m_target_attr != actual->m_target_attr
                    || required->m_contiguous_attr != actual->m_contiguous_attr
                    || required->m_is_volatile != actual->m_is_volatile
                    || required->m_is_asynchronous != actual->m_is_asynchronous
                    || required->n_codims != actual->n_codims) {
                trait_error("target, contiguous, volatile, asynchronous or codimension attribute of argument '"
                    + std::string(required->m_name) + "' does not match trait method '"
                    + required_name + "'", loc);
            }
            j++;
        }
        if (bool(requirement->m_return_var) != bool(procedure->m_return_var)) {
            trait_error("function or subroutine category does not match trait method '"
                + required_name + "'", loc);
        }
        if (requirement->m_return_var) {
            int required_rank = ASRUtils::extract_n_dims_from_ttype(
                ASRUtils::expr_type(requirement->m_return_var));
            int actual_rank = ASRUtils::extract_n_dims_from_ttype(
                ASRUtils::expr_type(procedure->m_return_var));
            if (required_rank != actual_rank) {
                trait_error("result rank does not match trait method '"
                    + required_name + "': expected rank "
                    + std::to_string(required_rank) + ", got rank "
                    + std::to_string(actual_rank), loc);
            }
            auto *req_res = ASRUtils::expr_to_variable_or_null(requirement->m_return_var);
            auto *act_res = ASRUtils::expr_to_variable_or_null(procedure->m_return_var);
            if (req_res && act_res &&
                    (req_res->m_contiguous_attr != act_res->m_contiguous_attr ||
                     req_res->m_target_attr != act_res->m_target_attr)) {
                trait_error("result attributes do not match trait method '"
                    + required_name + "'", loc);
            }
        }
        if (requirement->m_return_var
                && !trait_binding_types_equal(requirement->m_return_var,
                    procedure->m_return_var, parameters, *requirement, binding,
                    associated, loc)) {
            trait_error("result type does not match trait method '"
                + required_name + "': expected "
                + ASRUtils::type_to_str_with_kind(
                    ASRUtils::expr_type(requirement->m_return_var),
                    requirement->m_return_var)
                + ", got " + ASRUtils::type_to_str_with_kind(
                    ASRUtils::expr_type(procedure->m_return_var),
                    procedure->m_return_var), loc);
        }
        auto *required_signature = ASRUtils::get_FunctionType(requirement);
        auto *actual_signature = ASRUtils::get_FunctionType(procedure);
        if ((required_signature->m_pure && !actual_signature->m_pure)
                || (required_signature->m_elemental != actual_signature->m_elemental)) {
            trait_error("procedure attributes do not match trait method '"
                + required_name + "'", loc);
        }
    }

    std::vector<ASR::ttype_t*> resolve_implements_types(AST::decl_attribute_t *attribute,
            ASR::symbol_t *&type_symbol, const Location &loc) {
        type_symbol = nullptr;
        std::string type_name;
        if (AST::is_a<AST::AttrGenericTypeParams_t>(*attribute)) {
            // Checked against the definition when the package was visited.
            type_name = to_lower(AST::down_cast<AST::AttrGenericTypeParams_t>(
                attribute)->m_name);
            auto *symbol = current_scope->get_symbol(type_name);
            if (!symbol && current_scope->parent && current_scope->asr_owner &&
                    ASR::is_a<ASR::symbol_t>(*current_scope->asr_owner) &&
                    ASR::is_a<ASR::GenericTypeExtension_t>(*ASR::down_cast<ASR::symbol_t>(
                        current_scope->asr_owner))) {
                symbol = current_scope->parent->get_symbol(type_name);
            }
            if (!symbol || !ASR::is_a<ASR::Struct_t>(*symbol) ||
                    !ASRUtils::generic_type_definition_metadata(
                        *ASR::down_cast<ASR::Struct_t>(symbol))) {
                trait_error("an implements statement for generic type '" + type_name +
                    "' must be in the module that defines it", loc);
            }
            type_symbol = symbol;
            return {ASRUtils::make_StructType_t_util(al, loc, symbol, true)};
        }
        if (AST::is_a<AST::AttrName_t>(*attribute)) {
            auto *name = AST::down_cast<AST::AttrName_t>(attribute);
            type_name = to_lower(name->m_name);
        } else if (AST::is_a<AST::AttrType_t>(*attribute)) {
            auto *type = AST::down_cast<AST::AttrType_t>(attribute);
            if (type->m_type == AST::decl_typeType::TypeType && type->m_name) {
                type_name = to_lower(type->m_name);
            }
        }
        if (!type_name.empty()) {
            auto *symbol = current_scope->resolve_symbol(type_name);
            if (symbol && ASR::is_a<ASR::Struct_t>(
                    *ASRUtils::symbol_get_past_external(symbol))) {
                type_symbol = symbol;
                return {ASRUtils::make_StructType_t_util(al, loc, symbol, true)};
            }
            attribute = bare_type_set_member(type_name, loc);
        }
        if (!attribute || !AST::is_a<AST::AttrType_t>(*attribute)) {
            trait_error("implements requires a concrete derived or intrinsic type", loc);
        }
        auto *spec = AST::down_cast<AST::AttrType_t>(attribute);
        std::string name = "__trait_implementation";
        if (spec->m_type == AST::TypeCharacter) {
            // Treat deferred length (`character(len=:)`) in `implements` as the
            // length wildcard (`character(len=*)`) so one conformance covers
            // strings of any length.
            AST::AttrType_t normalized = *spec;
            Vec<AST::kind_item_t> items;
            items.reserve(al, spec->n_kind);
            for (size_t i = 0; i < spec->n_kind; i++) {
                AST::kind_item_t item = spec->m_kind[i];
                std::string id = item.m_id ? to_lower(item.m_id) : "";
                if (item.m_type == AST::kind_item_typeType::Colon &&
                        (id == "len" || (id.empty() && i == 0))) {
                    item.m_type = AST::kind_item_typeType::Star;
                }
                items.push_back(al, item);
            }
            normalized.m_kind = items.size() ? items.p : nullptr;
            normalized.n_kind = items.size();
            return character_type_set_members(normalized, name);
        }
        if (spec->m_type != AST::TypeInteger && spec->m_type != AST::TypeReal &&
                spec->m_type != AST::TypeComplex && spec->m_type != AST::TypeLogical &&
                spec->m_type != AST::TypeDoublePrecision &&
                spec->m_type != AST::TypeDoubleComplex) {
            trait_error("intrinsic implementations require a scalar intrinsic type", loc);
        }
        if (auto category = type_set_kind_wildcard(*spec)) {
            std::vector<ASR::ttype_t*> types;
            for (int64_t kind : ASRUtils::supported_kinds(*category)) {
                types.push_back(ASRUtils::TYPE(
                    *category == ASR::ttypeType::Integer ? ASR::make_Integer_t(al, loc, kind) :
                    *category == ASR::ttypeType::Real ? ASR::make_Real_t(al, loc, kind) :
                    *category == ASR::ttypeType::Logical ? ASR::make_Logical_t(al, loc, kind) :
                    ASR::make_Complex_t(al, loc, kind)));
            }
            return types;
        }
        Vec<ASR::dimension_t> dims;
        dims.reserve(al, 0);
        return {determine_type(loc, name, attribute, false, false, dims,
            nullptr, type_symbol, current_procedure_abi_type)};
    }

    void complete_trait_implementation(const AST::Implements_t &x) {
        ASR::symbol_t *type_symbol = nullptr;
        auto types = resolve_implements_types(x.m_implementing_type, type_symbol,
            x.m_implementing_type->base.loc);
        if (x.m_end_type) {
            ASR::symbol_t *end_symbol = nullptr;
            auto end_types = resolve_implements_types(x.m_end_type, end_symbol,
                x.m_end_type->base.loc);
            bool matches = ASRUtils::symbol_get_past_external(type_symbol) ==
                ASRUtils::symbol_get_past_external(end_symbol);
            if (matches && !type_symbol) {
                matches = types.size() == end_types.size();
                for (size_t i = 0; matches && i < types.size(); i++) {
                    matches = ASRUtils::type_set_members_equal(types[i], end_types[i]);
                }
            }
            if (!matches) {
                trait_error("end implements type does not match its implementing type",
                    x.m_end_type->base.loc);
            }
        }
        auto *structure = type_symbol ? ASR::down_cast<ASR::Struct_t>(
            ASRUtils::symbol_get_past_external(type_symbol)) : nullptr;
        if (structure && structure->m_is_abstract) {
            trait_error("an implements block cannot target an abstract type",
                x.base.base.loc);
        }
        std::map<std::string, ASR::trait_binding_t> declared;
        std::vector<DeclaredTraitOperation> operations;
        bool generic_definition = structure &&
            ASRUtils::generic_type_definition_metadata(*structure);
        auto bound_procedure = [&](const char *name, const Location &loc) {
            ASR::symbol_t *procedure = current_scope->resolve_symbol(to_lower(name));
            if (!ASRUtils::trait_method_function(procedure)) {
                trait_error("trait implementation procedure '" + std::string(name) +
                    "' is not defined", loc);
            }
            return ASRUtils::symbol_get_past_external(procedure);
        };
        for (size_t i = 0; i < x.n_procedures; i++) {
            // The initializers of a generic type's implements statement were
            // bound to the type with its package.
            if (generic_definition &&
                    AST::is_a<AST::InitialProcedure_t>(*x.m_procedures[i])) continue;
            if (AST::is_a<AST::InitialProcedure_t>(*x.m_procedures[i])) {
                auto *initial = AST::down_cast<AST::InitialProcedure_t>(x.m_procedures[i]);
                if (structure && type_symbol != &structure->base) {
                    trait_error("initializers can be bound only in the unit that "
                        "declares the type", initial->base.base.loc);
                }
                for (size_t j = 0; j < initial->n_names; j++) {
                    operations.push_back({ASR::down_cast<ASR::type_set_operation_t>(
                            ASR::make_TypeSetConversion_t(al, initial->base.base.loc)),
                        bound_procedure(initial->m_names[j], initial->base.base.loc),
                        initial->base.base.loc, false});
                }
                continue;
            }
            if (AST::is_a<AST::OperatorProcedure_t>(*x.m_procedures[i])) {
                auto *bound = AST::down_cast<AST::OperatorProcedure_t>(x.m_procedures[i]);
                bool is_static = false;
                for (size_t j = 0; j < bound->n_attr; j++) {
                    auto *attribute = bound->m_attr[j];
                    if (AST::is_a<AST::SimpleAttribute_t>(*attribute) &&
                            AST::down_cast<AST::SimpleAttribute_t>(attribute)->m_attr ==
                            AST::simple_attributeType::AttrStatic) {
                        is_static = true;
                    } else if (AST::is_a<AST::AttrPass_t>(*attribute)) {
                        trait_error("a static binding cannot have a passed-object argument",
                            attribute->base.loc);
                    } else if (!AST::is_a<AST::SimpleAttribute_t>(*attribute) ||
                            AST::down_cast<AST::SimpleAttribute_t>(attribute)->m_attr !=
                            AST::simple_attributeType::AttrPublic) {
                        trait_error("this operator binding attribute is not implemented yet",
                            attribute->base.loc);
                    }
                }
                if (!is_static) {
                    trait_error("operator bindings without the static attribute are not "
                        "implemented yet", bound->base.base.loc);
                }
                auto *operation = trait_operator_operation(bound->m_op, bound->base.base.loc);
                for (size_t j = 0; j < bound->n_names; j++) {
                    operations.push_back({operation,
                        bound_procedure(bound->m_names[j], bound->base.base.loc),
                        bound->base.base.loc, false});
                }
                continue;
            }
            if (is_implements_type_binding(x, *x.m_procedures[i])) continue;
            if (!AST::is_a<AST::DerivedTypeProc_t>(*x.m_procedures[i])) {
                trait_error("this trait binding form is not implemented yet",
                    x.m_procedures[i]->base.loc);
            }
            auto *declaration = AST::down_cast<AST::DerivedTypeProc_t>(x.m_procedures[i]);
            if (is_local_private_implements_helper(x, *declaration)) continue;
            ASR::trait_binding_t binding;
            binding.loc = declaration->base.base.loc;
            binding.m_member = nullptr;
            binding.m_procedure = nullptr;
            binding.m_self_argument = nullptr;
            binding.m_is_nopass = false;
            bool has_pass = false, is_static = false;
            for (size_t j = 0; j < declaration->n_attr; j++) {
                AST::decl_attribute_t *attribute = declaration->m_attr[j];
                if (AST::is_a<AST::AttrPass_t>(*attribute)) {
                    has_pass = true;
                    auto *pass = AST::down_cast<AST::AttrPass_t>(attribute);
                    binding.m_self_argument = pass->m_name
                        ? s2c(al, to_lower(pass->m_name)) : nullptr;
                } else if (AST::is_a<AST::SimpleAttribute_t>(*attribute)) {
                    auto attr = AST::down_cast<AST::SimpleAttribute_t>(attribute)->m_attr;
                    if (attr == AST::simple_attributeType::AttrNoPass) {
                        binding.m_is_nopass = true;
                    } else if (attr == AST::simple_attributeType::AttrStatic) {
                        // Bound to the type rather than its instances.
                        is_static = true;
                        binding.m_is_nopass = true;
                    } else if (attr != AST::simple_attributeType::AttrPublic) {
                        trait_error("a trait witness must be a public, nondeferred binding",
                            attribute->base.loc);
                    }
                } else {
                    trait_error("this trait binding attribute is not implemented yet",
                        attribute->base.loc);
                }
            }
            if (has_pass && is_static) {
                trait_error("a static binding cannot have a passed-object argument",
                    binding.loc);
            }
            if (has_pass && binding.m_is_nopass) {
                trait_error("a binding cannot specify both pass and nopass", binding.loc);
            }
            for (size_t j = 0; j < declaration->n_symbols; j++) {
                auto *symbol = AST::down_cast<AST::UseSymbol_t>(declaration->m_symbols[j]);
                std::string name = to_lower(symbol->m_local_rename
                    ? symbol->m_local_rename : symbol->m_remote_sym);
                ASR::symbol_t *procedure = current_scope->resolve_symbol(
                    to_lower(symbol->m_remote_sym));
                if (!ASRUtils::trait_method_function(procedure)) {
                    trait_error("trait implementation procedure '"
                        + std::string(symbol->m_remote_sym) + "' is not defined", binding.loc);
                }
                binding.m_procedure = ASRUtils::symbol_get_past_external(procedure);
                if (!declared.emplace(name, binding).second) {
                    trait_error("duplicate trait method binding '" + name + "'", binding.loc);
                }
            }
        }
        std::vector<ASR::symbol_t*> traits;
        for (size_t i = 0; i < x.n_traits; i++) {
            traits.push_back(&resolve_trait(x.m_traits[i], x.base.base.loc)->base);
        }
        for (ASR::ttype_t *type : types) {
            complete_trait_implementation(type, type_symbol, traits, declared,
                x.base.base.loc, false, &operations);
        }
        for (const auto &operation : operations) {
            // Further initializers only overload the constructor.
            if (!operation.used && !ASR::is_a<ASR::TypeSetConversion_t>(*operation.operation)) {
                trait_error("procedure '" + std::string(ASRUtils::symbol_name(
                    operation.procedure)) + "' bound to " +
                    ASRUtils::trait_operation_display_name(*operation.operation) +
                    " implements no requirement of the adopted traits", operation.loc);
            }
        }
    }

    void complete_type_trait_implementation(ASR::Struct_t &structure,
            const std::vector<ASR::symbol_t*> &traits,
            const std::map<std::string, ASR::trait_binding_t> &declared,
            const Location &loc, bool allow_deferred) {
        ASR::symbol_t *type_symbol = ASRUtils::import_type_declaration(
            al, &structure.base, current_scope);
        ASR::ttype_t *type = ASRUtils::make_StructType_t_util(
            al, loc, type_symbol, true);
        complete_trait_implementation(type, type_symbol, traits, declared, loc, allow_deferred);
    }

    // The member's signature with `itself` the implementing type, named as a
    // source names the member, to compare procedures with it.
    ASR::Function_t *implemented_trait_signature(ASR::symbol_t *member,
            ASR::ttype_t *type, ASR::symbol_t *type_symbol, SymbolTable *scope,
            const Location &loc) {
        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> types;
        types[ASRUtils::trait_itself_name] = {ASRUtils::duplicate_type(al, type), type_symbol};
        std::map<std::string, ASR::symbol_t*> symbols;
        std::string name = scope->get_unique_name(ASRUtils::symbol_name(
            ASRUtils::symbol_get_past_external(member)));
        size_t n_diagnostics = diag.diagnostics.size();
        auto *signature = ASRUtils::trait_method_function(instantiate_symbol(al, scope,
            types, symbols, name, ASRUtils::symbol_get_past_external(member), diag));
        if (!signature || diag.diagnostics.size() > n_diagnostics) {
            trait_error("cannot construct the implemented interface of '" +
                ASRUtils::trait_member_display_name(member) + "'", loc);
        }
        return signature;
    }

    // The intrinsic initializer or operation of an intrinsic type that an
    // acknowledged conformance binds: a procedure of the unit that declares
    // the conformance, with the member's signature. `bound` are the bindings
    // of this conformance so far.
    ASR::symbol_t *intrinsic_trait_operation(ASR::symbol_t *member,
            const ASR::type_set_operation_t &operation, ASR::ttype_t *type,
            const ASR::Trait_t &trait, const Vec<ASR::trait_binding_t> &bound,
            const Location &loc) {
        std::string type_name = ASRUtils::type_to_str_fortran_symbol(type, nullptr, true);
        std::string display = ASRUtils::trait_member_display_name(member);
        std::string operation_name = ASRUtils::symbol_name(
            ASRUtils::symbol_get_past_external(member));
        if (!operation_name.empty() && operation_name[0] == '~') {
            operation_name = operation_name.substr(1);
        }
        // An equal requirement that this or another conformance of this unit
        // acknowledges for the type is the same intrinsic operation.
        auto *required = ASRUtils::trait_method_function(member);
        auto acknowledges = [&](const ASR::trait_binding_t &binding) {
            auto *acknowledged = ASRUtils::trait_member_operation(binding.m_member);
            if (!acknowledged || !ASRUtils::same_trait_operation(*acknowledged, operation)) {
                return false;
            }
            auto *prev_fn = ASRUtils::trait_method_function(binding.m_member);
            if (!ASRUtils::trait_operation_signatures_equal(*prev_fn, *required)) {
                return false;
            }
            for (size_t i = 0; i < required->n_args; i++) {
                if (to_lower(ASRUtils::EXPR2VAR(prev_fn->m_args[i])->m_name) !=
                        to_lower(ASRUtils::EXPR2VAR(required->m_args[i])->m_name)) {
                    return false;
                }
            }
            return true;
        };
        for (size_t i = 0; i < bound.size(); i++) {
            if (acknowledges(bound[i])) return bound[i].m_procedure;
        }
        for (const auto &entry : current_scope->get_scope()) {
            if (!ASR::is_a<ASR::TraitImplementation_t>(*entry.second)) continue;
            auto *previous = ASR::down_cast<ASR::TraitImplementation_t>(entry.second);
            if (previous->m_type_declaration || !ASRUtils::type_set_members_equal(
                    previous->m_implementing_type, type)) continue;
            for (size_t i = 0; i < previous->n_bindings; i++) {
                if (acknowledges(previous->m_bindings[i])) {
                    return previous->m_bindings[i].m_procedure;
                }
            }
        }
        std::string name = current_scope->get_unique_name(std::string(trait.m_name) +
            "{" + ASRUtils::get_type_code(type) + "}_" + operation_name);
        auto *procedure = implemented_trait_signature(member, type, nullptr,
            current_scope, loc);
        current_scope->erase_symbol(procedure->m_name);
        procedure->m_name = s2c(al, name);
        current_scope->add_symbol(name, &procedure->base);
        auto *signature = ASRUtils::get_FunctionType(procedure);
        signature->m_deftype = ASR::deftypeType::Implementation;
        signature->m_is_restriction = false;
        procedure->m_access = ASR::accessType::Private;
        ASR::asr_t *expression = nullptr;
        // A detached lookup scope ensures intrinsic operations cannot pick up
        // user-defined operator overloads.
        SymbolTable intrinsic_scope(nullptr);
        size_t diagnostic_start = diag.diagnostics.size();
        try {
            if (ASR::is_a<ASR::TypeSetConversion_t>(operation)) {
                auto *source = procedure->n_args == 1
                    ? ASRUtils::expr_type(procedure->m_args[0]) : nullptr;
                if (!source || ASRUtils::is_array(source) ||
                        !(ASR::is_a<ASR::Integer_t>(*source) ||
                          ASR::is_a<ASR::Real_t>(*source) ||
                          ASR::is_a<ASR::Complex_t>(*source)) ||
                        !(ASR::is_a<ASR::Integer_t>(*type) ||
                          ASR::is_a<ASR::Real_t>(*type) ||
                          ASR::is_a<ASR::Complex_t>(*type))) {
                    throw SemanticAbort();
                }
                expression = intrinsic_type_conversion(type, procedure->m_args[0], loc);
            } else if (ASR::is_a<ASR::TypeSetBinary_t>(operation)) {
                AST::BinOp_t source{};
                source.base.base.loc = loc;
                switch (ASR::down_cast<ASR::TypeSetBinary_t>(&operation)->m_op) {
                    case ASR::binopType::Add: source.m_op = AST::Add; break;
                    case ASR::binopType::Sub: source.m_op = AST::Sub; break;
                    case ASR::binopType::Mul: source.m_op = AST::Mul; break;
                    case ASR::binopType::Div: source.m_op = AST::Div; break;
                    case ASR::binopType::Pow: source.m_op = AST::Pow; break;
                    default: throw SemanticAbort();
                }
                ASR::expr_t *left = procedure->m_args[0], *right = procedure->m_args[1];
                visit_BinOp2(al, source, left, right, expression,
                    binop2str[source.m_op], &intrinsic_scope);
            } else {
                AST::Compare_t source{};
                source.base.base.loc = loc;
                switch (ASR::down_cast<ASR::TypeSetComparison_t>(&operation)->m_op) {
                    case ASR::cmpopType::Eq: source.m_op = AST::Eq; break;
                    case ASR::cmpopType::NotEq: source.m_op = AST::NotEq; break;
                    case ASR::cmpopType::Lt: source.m_op = AST::Lt; break;
                    case ASR::cmpopType::LtE: source.m_op = AST::LtE; break;
                    case ASR::cmpopType::Gt: source.m_op = AST::Gt; break;
                    case ASR::cmpopType::GtE: source.m_op = AST::GtE; break;
                }
                ASR::expr_t *left = procedure->m_args[0], *right = procedure->m_args[1];
                CommonVisitorMethods::visit_Compare(al, source, left, right,
                    expression, cmpop2str[source.m_op], &intrinsic_scope,
                    current_function_dependencies, current_module_dependencies,
                    compiler_options, diag);
            }
        } catch (const SemanticAbort &) {
            diag.diagnostics.erase(diag.diagnostics.begin() + diagnostic_start,
                diag.diagnostics.end());
            current_scope->erase_symbol(name);
            trait_error("the intrinsic " + display + " of " + type_name +
                " does not accept the arguments required by trait '" +
                std::string(trait.m_name) + "'", loc);
        }
        ASR::expr_t *value = ASRUtils::EXPR(expression);
        ASR::ttype_t *result = ASRUtils::expr_type(procedure->m_return_var);
        if (!ASRUtils::types_equal(ASRUtils::expr_type(value), result, nullptr, nullptr)) {
            current_scope->erase_symbol(name);
            trait_error("the intrinsic " + display + " of " + type_name + " returns " +
                ASRUtils::type_to_str_fortran_symbol(ASRUtils::expr_type(value), nullptr, true) +
                ", not the result " + ASRUtils::type_to_str_fortran_symbol(result, nullptr, true) +
                " required by trait '" + std::string(trait.m_name) + "'", loc);
        }
        Vec<ASR::stmt_t*> body;
        body.reserve(al, 1);
        body.push_back(al, ASRUtils::STMT(ASRUtils::make_Assignment_t_util(
            al, loc, procedure->m_return_var, value, nullptr, false, false)));
        procedure->m_body = body.p;
        procedure->n_body = body.size();
        return &procedure->base;
    }

    // The procedure bound to an initializer or operator requirement: the
    // single declared procedure, or for an initializer also the single
    // initializer the type already binds, whose signature matches the
    // member's with `itself` the implementing type, or for an intrinsic type,
    // which cannot redefine them, its intrinsic initializer or operation.
    ASR::trait_binding_t bind_trait_operation(ASR::symbol_t *member,
            const ASR::type_set_operation_t &operation, ASR::ttype_t *type,
            ASR::symbol_t *type_symbol, const ASR::Trait_t &trait,
            std::vector<DeclaredTraitOperation> *declared,
            const Vec<ASR::trait_binding_t> &bound, const Location &loc) {
        std::string display = ASRUtils::trait_member_display_name(member);
        std::string type_name = type_symbol
            ? ASRUtils::symbol_name(ASRUtils::symbol_get_past_external(type_symbol))
            : ASRUtils::type_to_str_fortran_symbol(type, nullptr, true);
        ASR::trait_binding_t binding;
        binding.loc = loc;
        binding.m_member = member;
        binding.m_procedure = nullptr;
        binding.m_self_argument = nullptr;
        binding.m_is_nopass = true;
        std::vector<DeclaredTraitOperation*> candidates;
        if (declared) {
            for (auto &entry : *declared) {
                if (ASRUtils::same_trait_operation(*entry.operation, operation)) {
                    candidates.push_back(&entry);
                }
            }
        }
        // The initializers the type's unit already bound to a nongeneric type
        // implement an initializer requirement too, whether this conformance is
        // acknowledged by the type's definition or by a later implements
        // statement, also of another unit.
        std::vector<DeclaredTraitOperation> bound_initializers;
        auto *structure = type_symbol ? ASRUtils::symbol_get_past_external(type_symbol) : nullptr;
        if (structure && ASR::is_a<ASR::TypeSetConversion_t>(operation) &&
                !ASRUtils::generic_type_definition_metadata(
                    *ASR::down_cast<ASR::Struct_t>(structure))) {
            for (ASR::symbol_t *initializer : type_initializers(structure)) {
                if (std::none_of(candidates.begin(), candidates.end(),
                        [&](DeclaredTraitOperation *candidate) {
                            return candidate->procedure == initializer;
                        })) {
                    bound_initializers.push_back({const_cast<ASR::type_set_operation_t*>(
                        &operation), initializer, loc, false});
                }
            }
            for (auto &entry : bound_initializers) candidates.push_back(&entry);
        }
        if (!type_symbol) {
            bool has_intrinsic_op = !(ASR::is_a<ASR::Logical_t>(*type) &&
                ASR::is_a<ASR::TypeSetComparison_t>(operation));
            if (has_intrinsic_op) {
                for (auto *candidate : candidates) {
                    trait_error("the intrinsic " + display + " of " + type_name +
                        " cannot be redefined", candidate->loc);
                }
                binding.m_procedure = intrinsic_trait_operation(member, operation, type,
                    trait, bound, loc);
                return binding;
            }
        }
        auto *scratch = al.make_new<SymbolTable>(current_scope);
        auto *required = implemented_trait_signature(member, type, type_symbol, scratch, loc);
        required->m_name = s2c(al, display);
        std::vector<DeclaredTraitOperation*> matches;
        std::vector<diag::Diagnostic> mismatches;
        for (auto *candidate : candidates) {
            size_t start = diag.diagnostics.size();
            ASR::trait_binding_t trial = binding;
            // `required` is the member's signature with `itself` replaced by the
            // implementing type, in a scratch scope: an operation requirement
            // infers no associated type of the conformance.
            TraitAssociatedInference unused;
            try {
                check_trait_binding(required,
                    ASRUtils::trait_method_function(candidate->procedure), type_symbol,
                    trial, candidate->loc, unused, type);
                matches.push_back(candidate);
            } catch (const SemanticAbort &) {
                mismatches.insert(mismatches.end(), diag.diagnostics.begin() + start,
                    diag.diagnostics.end());
                diag.diagnostics.erase(diag.diagnostics.begin() + start,
                    diag.diagnostics.end());
            }
        }
        if (matches.size() > 1) {
            trait_error("ambiguous bindings of " + display + " required by trait '" +
                std::string(trait.m_name) + "': procedures '" +
                ASRUtils::symbol_name(matches[0]->procedure) + "' and '" +
                ASRUtils::symbol_name(matches[1]->procedure) + "' both match",
                matches[1]->loc);
        }
        if (matches.empty()) {
            if (candidates.size() == 1 && !mismatches.empty()) {
                diag.diagnostics.insert(diag.diagnostics.end(), mismatches.begin(),
                    mismatches.end());
                throw SemanticAbort();
            }
            trait_error("type '" + type_name + "' does not bind " +
                (ASR::is_a<ASR::TypeSetConversion_t>(operation) ? "an initializer" : display) +
                " matching the requirement of trait '" + std::string(trait.m_name) + "'",
                candidates.empty() ? loc : candidates[0]->loc);
        }
        matches[0]->used = true;
        binding.loc = matches[0]->loc;
        binding.m_procedure = matches[0]->procedure;
        return binding;
    }

    // The specifics of the generic binding `name` of the derived type
    // `structure`, also before the bindings of the types declared in this
    // unit are created: those of its parent's binding of the name, each
    // overridden by the type's binding of its name, then its own, as
    // add_generic_class_procedures and inherit_generic_class_procedures
    // create the binding. Empty if the name is not a generic binding.
    std::vector<ASR::symbol_t*> effective_generic_binding(ASR::Struct_t &structure,
            const std::string &name) {
        std::vector<ASR::symbol_t*> result;
        auto resolve = [&](const std::string &specific) {
            for (ASR::Struct_t *s = &structure; s; ) {
                if (auto *procedure = s->m_symtab->get_symbol(specific)) return procedure;
                s = s->m_parent ? ASR::down_cast<ASR::Struct_t>(
                    ASRUtils::symbol_get_past_external(s->m_parent)) : nullptr;
            }
            return (ASR::symbol_t*)nullptr;
        };
        std::set<std::string> names;
        auto add = [&](const std::string &specific, ASR::symbol_t *fallback) {
            if (!names.insert(specific).second) return;
            ASR::symbol_t *procedure = resolve(specific);
            if (!procedure || !ASR::is_a<ASR::StructMethodDeclaration_t>(
                    *ASRUtils::symbol_get_past_external(procedure))) procedure = fallback;
            if (procedure) result.push_back(procedure);
        };
        auto *own = structure.m_symtab->get_symbol(name);
        if (own && ASR::is_a<ASR::GenericProcedure_t>(*ASRUtils::symbol_get_past_external(own))) {
            // Created, and merged with the parent's.
            auto *generic = ASR::down_cast<ASR::GenericProcedure_t>(
                ASRUtils::symbol_get_past_external(own));
            result.assign(generic->m_procs, generic->m_procs + generic->n_procs);
            return result;
        }
        if (own) return result;
        if (structure.m_parent) {
            auto *parent = ASR::down_cast<ASR::Struct_t>(
                ASRUtils::symbol_get_past_external(structure.m_parent));
            for (auto *specific : effective_generic_binding(*parent, name)) {
                add(ASRUtils::symbol_name(specific), specific);
            }
        }
        auto type = generic_class_procedures.find(structure.m_name);
        if (type != generic_class_procedures.end() &&
                current_scope->get_symbol(structure.m_name) == &structure.base) {
            auto binding = type->second.find(name);
            if (binding != type->second.end()) {
                for (const std::string &specific : binding->second) add(specific, nullptr);
            }
        }
        return result;
    }

    // A binding `binding` of an implements block of the message `name` and
    // the type's generic binding of that name, of which it is not a
    // specific, are one generic (E6): the binding and each specific must be
    // distinguishable, unless one of them is a generic procedure and the
    // other is not, which resolution prefers.
    void check_implements_block_binding_distinguishable(ASR::Struct_t &structure,
            const std::string &name, const ASR::trait_binding_t &binding) {
        std::vector<ASR::symbol_t*> specifics;
        for (ASR::Struct_t *s = &structure; s && specifics.empty(); ) {
            specifics = effective_generic_binding(*s, name);
            if (specifics.empty() && s->m_symtab->get_symbol(name)) break;
            s = s->m_parent ? ASR::down_cast<ASR::Struct_t>(
                ASRUtils::symbol_get_past_external(s->m_parent)) : nullptr;
        }
        ASR::symbol_t *procedure = ASRUtils::symbol_get_past_external(binding.m_procedure);
        ASR::Function_t *fa = ASRUtils::trait_method_function(procedure);
        if (!fa) return;
        for (auto *specific : specifics) {
            size_t pb;
            ASR::Function_t *fb = generic_specific_procedure(specific, pb);
            if (fb == fa) return;
        }
        size_t pa = fa->n_args;
        if (!binding.m_is_nopass) {
            for (size_t i = 0; i < fa->n_args; i++) {
                if (binding.m_self_argument && std::string(ASRUtils::symbol_name(
                        ASR::down_cast<ASR::Var_t>(fa->m_args[i])->m_v)) ==
                        binding.m_self_argument) pa = i;
            }
        }
        if (pa == fa->n_args) pa = SIZE_MAX;
        bool generic = ASRUtils::is_generic_specific(procedure);
        for (auto *specific : specifics) {
            size_t pb;
            ASR::Function_t *fb = generic_specific_procedure(specific, pb);
            if (!fb || generic != ASRUtils::is_generic_specific(specific) ||
                    generic_procedures_distinguishable(fa, pa, fb, pb)) continue;
            diag.add(diag::Diagnostic("the binding '" + std::string(ASRUtils::symbol_name(
                procedure)) + "' of the message '" + name + "' of trait '" +
                ASRUtils::symbol_name(ASRUtils::get_asr_owner(
                    ASRUtils::symbol_get_past_external(binding.m_member))) +
                "' in an implements block is not distinguishable from the specific '" +
                ASRUtils::symbol_name(ASRUtils::symbol_get_past_external(specific)) +
                "' of the generic binding '" + name + "' of type '" + structure.m_name +
                "', with which it is one generic: some reference matches both",
                diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {binding.loc})}));
            if (!compiler_options.continue_compilation) throw SemanticAbort();
        }
    }

    // The type-bound procedure of the implementing type that implements the
    // message `member`, among the specifics of the type's binding `binding`
    // of the message's name: a generic binding, or, for one of overloaded
    // generic messages (E6), also a single procedure. Exactly one specific
    // must correspond to the message.
    ASR::symbol_t *select_trait_message_specific(ASR::symbol_t *member,
            const std::string &binding, const std::vector<ASR::symbol_t*> &specifics,
            ASR::symbol_t *type_symbol, ASR::ttype_t *type,
            bool overloaded, TraitAssociatedInference &associated,
            const ASR::Trait_t &trait, const Location &loc) {
        std::vector<ASR::symbol_t*> candidates;
        for (auto *symbol : specifics) {
            auto *specific = ASRUtils::symbol_get_past_external(symbol);
            if (ASR::is_a<ASR::StructMethodDeclaration_t>(*specific)) {
                candidates.push_back(specific);
            }
        }
        if (candidates.empty()) return nullptr;
        auto *required = ASRUtils::trait_method_function(member);
        std::vector<ASR::symbol_t*> matches;
        std::vector<std::string> reasons;
        for (auto *candidate : candidates) {
            auto *specific = ASR::down_cast<ASR::StructMethodDeclaration_t>(candidate);
            if (specific->m_is_deferred) continue;
            ASR::trait_binding_t trial;
            trial.loc = loc;
            trial.m_member = member;
            trial.m_procedure = ASRUtils::symbol_get_past_external(specific->m_proc);
            trial.m_self_argument = specific->m_self_argument;
            trial.m_is_nopass = specific->m_is_nopass;
            TraitAssociatedInference inference = associated;
            std::string error = trait_trial([&]() {
                check_trait_binding(required, ASRUtils::trait_method_function(
                    trial.m_procedure), type_symbol, trial, loc, inference, type);
            });
            if (error.empty()) {
                matches.push_back(candidate);
            } else {
                reasons.push_back(std::string(specific->m_name) + ": " + error);
            }
        }
        std::string description = std::string(ASRUtils::trait_method_template(*required)
                ? "generic message '" : "message '") +
            trait_message_label(member, trait_overload_set(member)) +
            "' of trait '" + std::string(trait.m_name) + "'";
        std::string type_name = type_symbol
            ? ASRUtils::symbol_name(ASRUtils::symbol_get_past_external(type_symbol))
            : ASRUtils::type_to_str_fortran_symbol(type, nullptr, true);
        if (matches.size() > 1) {
            trait_error("ambiguous implementation of " + description + ": the specifics '" +
                std::string(ASRUtils::symbol_name(matches[0])) + "' and '" +
                std::string(ASRUtils::symbol_name(matches[1])) + "' of binding '" +
                binding + "' of type '" + type_name +
                "' both match it", loc);
        }
        if (matches.empty()) {
            if (!overloaded && candidates.size() == 1) return candidates[0];
            std::string message = "type '" + type_name + "' does not implement the " +
                (overloaded ? "overloaded " : "") + description +
                ": no specific of its binding '" + binding + "' matches it";
            for (const auto &reason : reasons) message += "\n    " + reason;
            diag.add(diag::Diagnostic(message, diag::Level::Error, diag::Stage::Semantic,
                {diag::Label("", {loc}), diag::Label("the message is declared here",
                    {required->base.base.loc}, false)}));
            throw SemanticAbort();
        }
        return matches[0];
    }

    void complete_trait_implementation(ASR::ttype_t *type, ASR::symbol_t *type_symbol,
            const std::vector<ASR::symbol_t*> &traits,
            const std::map<std::string, ASR::trait_binding_t> &declared,
            const Location &loc, bool allow_deferred,
            std::vector<DeclaredTraitOperation> *operations = nullptr) {
        auto *structure = type_symbol ? ASR::down_cast<ASR::Struct_t>(
            ASRUtils::symbol_get_past_external(type_symbol)) : nullptr;
        std::vector<ASRUtils::TraitHierarchy> hierarchies;
        // The messages of each name of all adopted traits.
        std::map<std::string, std::vector<ASR::symbol_t*>> methods;
        std::vector<ASR::symbol_t*> messages;
        for (auto *symbol : traits) {
            auto *trait = ASR::down_cast<ASR::Trait_t>(
                ASRUtils::symbol_get_past_external(symbol));
            if (trait->m_kind == ASR::trait_kindType::IntrinsicTypeSet) {
                trait_error("a type-set trait cannot be manually implemented",
                    loc);
            }
            hierarchies.push_back(checked_trait_hierarchy(*trait, loc));
            for (ASR::symbol_t *member : hierarchies.back().members) {
                // Initializer and operator requirements are bound by signature.
                if (ASRUtils::trait_member_operation(member)) continue;
                auto &known = methods[ASRUtils::trait_message_name(member)];
                if (std::find(known.begin(), known.end(), member) != known.end()) continue;
                for (auto *previous : known) {
                    if (ASRUtils::get_asr_owner(previous) == ASRUtils::get_asr_owner(member)) {
                        continue;
                    }
                    combine_trait_messages(*ASRUtils::trait_method_function(previous),
                        *ASRUtils::trait_method_function(member), loc);
                }
                known.push_back(member);
                messages.push_back(member);
            }
        }
        std::set<std::string> used;
        // The names whose implements-block binding was checked against the
        // type's generic binding.
        std::set<std::string> distinguished;
        for (size_t i = 0; i < traits.size(); i++) {
            const auto &hierarchy = hierarchies[i];
            const ASR::Trait_t *trait = hierarchy.traits.front();
            Vec<ASR::trait_binding_t> bindings;
            bindings.reserve(al, hierarchy.members.size());
            bool complete = true;
            TraitAssociatedInference associated;
            for (ASR::symbol_t *member : hierarchy.members) {
                if (auto *operation = ASRUtils::trait_member_operation(member)) {
                    ASR::trait_binding_t binding = bind_trait_operation(member, *operation,
                        type, type_symbol, *trait, operations, bindings, loc);
                    binding.m_member = reference_trait_member(member, current_scope, loc);
                    binding.m_procedure = make_operator_proc_visible(
                        binding.m_procedure, "trait", current_scope);
                    bindings.push_back(al, binding);
                    continue;
                }
                // Overloaded generic messages (E6), also of several adopted
                // traits, are implemented by the specifics of a generic
                // binding of their name.
                std::string message = ASRUtils::trait_message_name(member);
                bool overloaded = ASRUtils::trait_message_is_overloaded(messages, member);
                ASR::trait_binding_t binding;
                auto found = declared.find(message);
                if (found != declared.end() && overloaded) {
                    trait_error("the overloaded generic message '" + message + "' of trait '" +
                        std::string(ASRUtils::symbol_name(ASRUtils::get_asr_owner(member))) +
                        "' cannot be bound in an implements block; it is implemented by the "
                        "specifics of the type's generic binding '" + message + "'",
                        found->second.loc);
                }
                if (found != declared.end()) {
                    binding = found->second;
                    used.insert(message);
                } else {
                    ASR::symbol_t *method = nullptr;
                    ASR::symbol_t *generic_binding = nullptr;
                    std::vector<ASR::symbol_t*> specifics;
                    for (ASR::Struct_t *s = structure; s && !method && specifics.empty(); ) {
                        specifics = effective_generic_binding(*s, message);
                        if (!specifics.empty()) {
                            generic_binding = s->m_symtab->get_symbol(message);
                        } else {
                            method = s->m_symtab->get_symbol(message);
                        }
                        s = s->m_parent ? ASR::down_cast<ASR::Struct_t>(
                            ASRUtils::symbol_get_past_external(s->m_parent)) : nullptr;
                    }
                    bool from_generic = !specifics.empty();
                    if (method && overloaded) specifics.push_back(method);
                    if (!specifics.empty()) {
                        method = select_trait_message_specific(member, message, specifics,
                            type_symbol, type, overloaded, associated, *trait, loc);
                    }
                    if (!method || !ASR::is_a<ASR::StructMethodDeclaration_t>(
                            *ASRUtils::symbol_get_past_external(method))) {
                        if (!method && allow_deferred) {
                            complete = false;
                            continue;
                        }
                        trait_error("missing implementation of trait method '"
                            + message + "'", loc);
                    }
                    auto *declaration = ASR::down_cast<ASR::StructMethodDeclaration_t>(
                        ASRUtils::symbol_get_past_external(method));
                    if (declaration->m_is_deferred) {
                        if (allow_deferred) {
                            complete = false;
                            continue;
                        }
                        trait_error("trait method '" + message + "' is deferred",
                            loc);
                    }
                    if (from_generic) {
                        if (generic_binding && ASR::is_a<ASR::GenericProcedure_t>(
                                *ASRUtils::symbol_get_past_external(generic_binding))) {
                            auto *gp = ASR::down_cast<ASR::GenericProcedure_t>(
                                ASRUtils::symbol_get_past_external(generic_binding));
                            if (gp->m_access != ASR::accessType::Public) {
                                trait_error("trait method '" + message + "' must have a public binding",
                                    loc);
                            }
                        }
                    } else if (declaration->m_access != ASR::accessType::Public) {
                        trait_error("trait method '" + message + "' must have a public binding",
                            loc);
                    }
                    binding.loc = loc;
                    binding.m_procedure = ASRUtils::symbol_get_past_external(declaration->m_proc);
                    binding.m_self_argument = declaration->m_self_argument;
                    binding.m_is_nopass = declaration->m_is_nopass;
                }
                binding.m_member = member;
                check_trait_binding(ASRUtils::trait_method_function(member),
                    ASRUtils::trait_method_function(binding.m_procedure), type_symbol,
                    binding, loc, associated, type);
                if (found != declared.end() && structure &&
                        distinguished.insert(message).second) {
                    check_implements_block_binding_distinguishable(*structure, message,
                        binding);
                }
                binding.m_member = reference_trait_member(
                    member, current_scope, loc);
                binding.m_procedure = make_operator_proc_visible(
                    binding.m_procedure, "trait", current_scope);
                bindings.push_back(al, binding);
            }
            if (!complete) continue;
            auto overlaps = [&](const ASR::TraitImplementation_t &previous) {
                return ASRUtils::trait_implementation_matches_type(previous, type_symbol, type) ||
                    (!type_symbol && !previous.m_type_declaration &&
                        ASRUtils::is_type_set_length_wildcard(type) &&
                        ASR::is_a<ASR::String_t>(*previous.m_implementing_type) &&
                        ASRUtils::types_equal(type, previous.m_implementing_type, nullptr, nullptr));
            };
            for (const auto &entry : current_scope->get_scope()) {
                if (!ASR::is_a<ASR::TraitImplementation_t>(*entry.second)) continue;
                auto *previous = ASR::down_cast<ASR::TraitImplementation_t>(entry.second);
                if (ASRUtils::symbol_get_past_external(previous->m_trait) == &trait->base
                        && overlaps(*previous)) {
                    trait_error("duplicate implementation of trait '"
                        + std::string(trait->m_name) + "'", loc);
                }
            }
            std::string name = current_scope->get_unique_name(
                "__implements_" + (structure ? std::string(structure->m_name)
                    : ASRUtils::get_type_code(type)) + "_" + trait->m_name);
            ASR::symbol_t *implementation = ASR::down_cast<ASR::symbol_t>(
                ASR::make_TraitImplementation_t(al, loc, current_scope,
                    s2c(al, name), ASRUtils::import_trait_type(al, type, current_scope),
                    type_symbol,
                    make_operator_proc_visible(traits[i], "trait", current_scope),
                    bindings.p, bindings.size(),
                    ASR::accessType::Public));
            for (auto *previous : visible_trait_implementations()) {
                if (!overlaps(*previous)) continue;
                if (!type_symbol && !previous->m_type_declaration) {
                    ASR::symbol_t *prev_owner = ASRUtils::get_asr_owner(&previous->base);
                    if (prev_owner && ASR::is_a<ASR::Module_t>(*prev_owner) &&
                            ASR::down_cast<ASR::Module_t>(prev_owner)->m_intrinsic &&
                            std::string(ASR::down_cast<ASR::Module_t>(prev_owner)->m_name) ==
                                "lfortran_intrinsic_generics") {
                        auto prev_hierarchy = checked_trait_hierarchy(*ASR::down_cast<ASR::Trait_t>(
                            ASRUtils::symbol_get_past_external(previous->m_trait)), loc);
                        if (std::find(prev_hierarchy.traits.begin(), prev_hierarchy.traits.end(),
                                trait) != prev_hierarchy.traits.end()) {
                            trait_error("intrinsic conformance of trait '"
                                + std::string(trait->m_name)
                                + "' in module 'generics' cannot be redeclared", loc);
                        }
                    }
                }
                ASR::symbol_t *conflict = ASRUtils::conflicting_trait_binding(
                    *previous, *ASR::down_cast<ASR::TraitImplementation_t>(implementation));
                if (conflict) {
                    trait_error("conflicting implementations of inherited trait method '"
                        + ASRUtils::trait_member_display_name(conflict)
                        + "': procedure and receiver bindings must agree",
                        loc);
                }
            }
            current_scope->add_symbol(name, implementation);
            create_trait_dictionaries(
                ASR::down_cast<ASR::TraitImplementation_t>(implementation));
            // A generic definition has no runtime evidence; its instances do.
            if (!structure || structure->m_is_abstract ||
                    ASRUtils::generic_type_definition_metadata(*structure)) continue;
            // A static-only child can still supply a runtime-eligible parent.
            for (auto *provided : hierarchies[i].traits) {
                create_runtime_trait_witness(
                    ASR::down_cast<ASR::TraitImplementation_t>(implementation),
                    ASRUtils::trait_runtime_contract(
                        const_cast<ASR::symbol_t*>(&provided->base)));
            }
        }
        for (const auto &entry : declared) {
            if (!used.count(entry.first)) {
                trait_error("binding methods outside the adopted traits is not implemented yet",
                    entry.second.loc);
            }
        }
    }

    void complete_trait_implementations() {
        auto adoptions = pending_type_adoptions.find(current_scope);
        if (adoptions != pending_type_adoptions.end()) {
            auto pending = std::move(adoptions->second);
            pending_type_adoptions.erase(adoptions);
            for (auto *structure : pending) {
                std::vector<ASR::symbol_t*> traits(structure->m_trait_obligations,
                    structure->m_trait_obligations + structure->n_trait_obligations);
                try {
                    complete_type_trait_implementation(*structure, traits, {},
                        structure->base.base.loc, structure->m_is_abstract);
                } catch (const SemanticAbort &) {
                    if (!compiler_options.continue_compilation) throw;
                    // A concrete type with an unfulfilled contract has no valid
                    // ASR. Finish diagnosing this unit, then discard it rather
                    // than exporting a partial conformance to later phases.
                    invalid_type_adoption_scopes.insert(current_scope);
                }
            }
        }
        auto found = pending_trait_implementations.find(current_scope);
        if (found == pending_trait_implementations.end()) return;
        auto pending = std::move(found->second);
        pending_trait_implementations.erase(found);
        for (const AST::Implements_t *implementation : pending) {
            try {
                complete_trait_implementation(*implementation);
            } catch (const SemanticAbort &) {
                if (!compiler_options.continue_compilation) throw;
            }
        }
    }

    // Record in ASR that the interface body `item` of an abstract interface
    // block declares no procedure: its name has no link name.
    void mark_abstract_interface_body(const AST::interface_item_t &item) {
        if (!AST::is_a<AST::InterfaceProc_t>(item)) {
            return;
        }
        AST::program_unit_t *proc = AST::down_cast<AST::InterfaceProc_t>(
            &item)->m_proc;
        char *name = nullptr;
        if (AST::is_a<AST::Subroutine_t>(*proc)) {
            name = AST::down_cast<AST::Subroutine_t>(proc)->m_name;
        } else if (AST::is_a<AST::Function_t>(*proc)) {
            name = AST::down_cast<AST::Function_t>(proc)->m_name;
        }
        if (name == nullptr) {
            return;
        }
        ASR::symbol_t *sym = current_scope->get_symbol(to_lower(name));
        if (sym == nullptr || !ASR::is_a<ASR::Function_t>(*sym)) {
            return;
        }
        ASR::Function_t *f = ASR::down_cast<ASR::Function_t>(sym);
        if (ASRUtils::get_FunctionType(f)->m_deftype
                != ASR::deftypeType::Interface) {
            return;
        }
        ASR::interface_body_t *body = al.make_new<ASR::interface_body_t>();
        body->loc = proc->base.loc;
        body->m_abstract = true;
        f->m_interface_body = body;
    }

    void visit_Interface(const AST::Interface_t &x) {
        // C1637 (J3/26-007r1): the interface-stmt of an interface-block that
        // is a requirement-specification shall specify ABSTRACT or DEFERRED.
        // Any other interface block declares procedures that already exist
        // (an external procedure with an explicit interface, or a generic
        // set built from procedures declared elsewhere), which is not what a
        // requirement states: a requirement only declares deferred arguments.
        if (is_requirement
                && !AST::is_a<AST::AbstractInterfaceHeader_t>(*x.m_header)
                && !AST::is_a<AST::DeferredInterfaceHeader_t>(*x.m_header)) {
            diag.add(diag::Diagnostic(
                "an interface block in a requirement must be a deferred or "
                "an abstract interface",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.m_header->base.loc})}));
            throw SemanticAbort();
        }
        if (AST::is_a<AST::InterfaceHeaderName_t>(*x.m_header)) {
            std::string generic_name = to_lower(AST::down_cast<AST::InterfaceHeaderName_t>(x.m_header)->m_name);
            interface_name = generic_name;
            std::vector<std::pair<std::string, Location>> proc_names;
            fill_interface_proc_names_with_loc(x, proc_names);
            std::vector<GenericSpecific> &specifics = generic_procedures[generic_name];
            for (auto &proc_name : proc_names) {
                specifics.push_back({proc_name.first, proc_name.second, current_scope});
            }
            interface_name.clear();
        } else if (AST::is_a<AST::InterfaceHeader_t>(*x.m_header) ||
                   AST::is_a<AST::AbstractInterfaceHeader_t>(*x.m_header)) {
            std::vector<std::string> proc_names;
            bool is_abstract = AST::is_a<AST::AbstractInterfaceHeader_t>(
                *x.m_header);
            for (size_t i = 0; i < x.n_items; i++) {
                visit_interface_item(*x.m_items[i]);
                if (is_abstract) {
                    mark_abstract_interface_body(*x.m_items[i]);
                } else if (AST::is_a<AST::InterfaceProc_t>(*x.m_items[i])) {
                    AST::program_unit_t *proc = AST::down_cast<
                        AST::InterfaceProc_t>(x.m_items[i])->m_proc;
                    if (AST::is_a<AST::Subroutine_t>(*proc)) {
                        bind_interface_body_to_cell_procedure(to_lower(
                            AST::down_cast<AST::Subroutine_t>(proc)->m_name));
                    } else if (AST::is_a<AST::Function_t>(*proc)) {
                        bind_interface_body_to_cell_procedure(to_lower(
                            AST::down_cast<AST::Function_t>(proc)->m_name));
                    }
                }
            }
        } else if (AST::is_a<AST::DeferredInterfaceHeader_t>(*x.m_header)) {
            // DEFERRED INTERFACE (R1503, J3/26-007r1): each interface body of
            // the block declares a deferred procedure (16.4.1.4), which is a
            // deferred argument, so the block only has a meaning in a scoping
            // unit that has deferred arguments: a requirement, a template or a
            // templated procedure.
            if (!has_deferred_args) {
                diag.add(diag::Diagnostic(
                    "a deferred interface can only appear in a requirement, "
                    "a template or a templated procedure",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.m_header->base.loc})}));
                throw SemanticAbort();
            }
            for (size_t i = 0; i < x.n_items; i++) {
                if (!AST::is_a<AST::InterfaceProc_t>(*x.m_items[i])) {
                    // A procedure statement names procedures that are already
                    // declared; it cannot declare a deferred one. The
                    // offending item is skipped rather than aborting the
                    // enclosing requirement or template, so that the rest of
                    // it is still checked.
                    diag.add(diag::Diagnostic(
                        "a deferred interface block can only contain "
                        "interface bodies",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.m_items[i]->base.loc})}));
                    continue;
                }
                AST::InterfaceProc_t *proc
                    = AST::down_cast<AST::InterfaceProc_t>(x.m_items[i]);
                // The deferred procedure that an interface body declares is a
                // deferred argument, so its name must be one of the deferred
                // arguments of the scoping unit (C1622 for the equivalent
                // DEFERRED PROCEDURE statement). With continued compilation the
                // body is skipped, so that the rest of the enclosing unit is
                // still checked.
                std::string proc_name;
                if (AST::is_a<AST::Subroutine_t>(*proc->m_proc)) {
                    proc_name = to_lower(AST::down_cast<AST::Subroutine_t>(
                        proc->m_proc)->m_name);
                } else if (AST::is_a<AST::Function_t>(*proc->m_proc)) {
                    proc_name = to_lower(AST::down_cast<AST::Function_t>(
                        proc->m_proc)->m_name);
                }
                if (std::find(deferred_args.begin(), deferred_args.end(),
                        proc_name) == deferred_args.end()) {
                    diag.add(diag::Diagnostic(
                        "'" + proc_name + "' is not a deferred argument of '"
                        + deferred_args_owner + "'",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {proc->m_proc->base.loc})}));
                    if (!compiler_options.continue_compilation) {
                        throw SemanticAbort();
                    }
                    continue;
                }
                // Unlike an ordinary interface body, this declares a deferred
                // procedure, so it is visited the same way as the subprogram
                // that a requirement currently uses to declare one: with
                // is_interface left unset, so that the resulting Function is
                // identical to the one that spelling produces.
                bool old_in_Subroutine = in_Subroutine;
                std::vector<std::string> old_procedure_args
                    = current_procedure_args;
                visit_program_unit(*proc->m_proc);
                in_Subroutine = old_in_Subroutine;
                current_procedure_args = old_procedure_args;
            }
        } else if (AST::is_a<AST::InterfaceHeaderOperator_t>(*x.m_header)) {
            std::string op = intrinsic2str[AST::down_cast<AST::InterfaceHeaderOperator_t>(x.m_header)->m_op];
            std::vector<GenericSpecific> specifics = interface_specifics(x);
            std::vector<GenericSpecific> &procs = overloaded_op_procs[op];
            procs.insert(procs.end(), specifics.begin(), specifics.end());
        } else if (AST::is_a<AST::InterfaceHeaderDefinedOperator_t>(*x.m_header)) {
            std::string op = to_lower(AST::down_cast<AST::InterfaceHeaderDefinedOperator_t>(x.m_header)->m_operator_name);
            std::vector<GenericSpecific> specifics = interface_specifics(x);
            std::vector<GenericSpecific> &procs = defined_op_procs[op];
            procs.insert(procs.end(), specifics.begin(), specifics.end());
        }  else if (AST::is_a<AST::InterfaceHeaderAssignment_t>(*x.m_header)) {
            fill_interface_proc_names_with_loc(x, assgn_proc_names_locations);
        }  else if (AST::is_a<AST::InterfaceHeaderWrite_t>(*x.m_header)) {
            std::string op_name = to_lower(AST::down_cast<AST::InterfaceHeaderWrite_t>(x.m_header)->m_id);
            if (op_name != "formatted" && op_name != "unformatted") {
                diag.add(diag::Diagnostic(
                    "Can only be `formatted` or `unformatted`",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.m_header->base.loc})}));
                throw SemanticAbort();
            }
            op_name = "~write_" + op_name;
            defined_op_procs[op_name] = interface_specifics(x);
        }  else if (AST::is_a<AST::InterfaceHeaderRead_t>(*x.m_header)) {
            std::string op_name = to_lower(AST::down_cast<AST::InterfaceHeaderRead_t>(x.m_header)->m_id);
            if (op_name != "formatted" && op_name != "unformatted") {
                diag.add(diag::Diagnostic(
                    "Can only be `formatted` or `unformatted`",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.m_header->base.loc})}));
                throw SemanticAbort();
            }
            op_name = "~read_" + op_name;
            defined_op_procs[op_name] = interface_specifics(x);
        }  else {
            diag.add(diag::Diagnostic(
                "Interface type not imlemented yet",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }
    }

    // A BLOCK DATA program unit gives initial values to common blocks. Its
    // declarations, and the values its DATA statements give them, belong to
    // its own scope; its views of the common blocks carry them to the
    // storage that every view of a block shares.
    void visit_BlockData(const AST::BlockData_t& x) {
        IgnoreTkrScope ignore_tkr_scope(*this, false);
        ScopingUnitScope scoping_unit_scope(*this, ScopingUnitKind::Other);
        PendingAttributeScope pending_attribute_scope(*this, x.m_items, x.n_items);
        ImplicitNoneScope implicit_none_scope(*this, x.m_items, x.n_items);
        SymbolTable *parent_scope = current_scope;
        std::string name;
        if (x.m_name) {
            name = to_lower(x.m_name);
            ASR::symbol_t* gs = parent_scope->get_symbol(name);
            if (gs) {
                diag.add(Diagnostic(
                    "Global name is already being used",
                    Level::Error, Stage::Semantic, {
                        Label("'" + std::string(x.m_name) + "' defined here", {gs->base.loc}),
                        Label("'" + std::string(x.m_name) + "' defined here again", {x.base.base.loc}),
                    }));
                throw SemanticAbort();
            }
        } else {
            // A Fortran name cannot contain `~`, so this names no other
            // global entity.
            name = parent_scope->get_unique_name("block_data~", false);
        }
        current_scope = al.make_new<SymbolTable>(parent_scope);
        // The unit owns its scope while its declarations are visited, as
        // what they look up, such as its implicit typing rules, is found
        // through the owner.
        ASR::BlockData_t *block_data = ASR::down_cast<ASR::BlockData_t>(
            ASR::down_cast<ASR::symbol_t>(ASR::make_BlockData_t(al,
                x.base.base.loc, current_scope, s2c(al, name),
                x.m_name ? s2c(al, name) : nullptr, nullptr, 0)));
        parent_scope->add_symbol(name, &block_data->base);
        SetChar saved_module_dependencies = current_module_dependencies;
        current_module_dependencies.clear(al);
        bool is_global_save_enabled_copy = is_global_save_enabled;
        std::set<std::string> explicit_save_symbols_copy = explicit_save_symbols;
        check_if_global_save_is_enabled(x);
        // As in the other scoping units, a rejected statement does not stop
        // the visit of the others when compilation continues after errors,
        // so that this unit's scope is left only at its end.
        auto visit_item = [&](AST::decl_stmt_t &item) {
            try {
                this->visit_decl_stmt(item);
            } catch (SemanticAbort &e) {
                if (!compiler_options.continue_compilation) throw e;
            }
        };
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Use)) continue;
            visit_item(*x.m_items[i]);
        }
        check_single_implicit_none(x);
        if (compiler_options.implicit_typing) {
            Location a_loc = x.base.base.loc;
            populate_implicit_dictionary(a_loc, implicit_dictionary);
            try {
                process_implicit_statements(x, implicit_dictionary);
            } catch (SemanticAbort &e) {
                if (!compiler_options.continue_compilation) throw e;
            }
            implicit_mapping[get_hash((ASR::asr_t*)block_data)] = implicit_dictionary;
        } else {
            for (size_t i=0; i<x.n_items; i++) {
                if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Implicit)) continue;
                if (!AST::is_a<AST::ImplicitNone_t>(*x.m_items[i])) {
                    diag.add(diag::Diagnostic(
                        "Implicit typing is not allowed, enable it by using --implicit-typing ",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.m_items[i]->base.loc})}));
                    if (!compiler_options.continue_compilation) {
                        throw SemanticAbort();
                    }
                }
            }
        }

        // The COMMON statements below are visited only after the other
        // declarations, so what they place in a common block is collected
        // here, while an array bound or a character length of this
        // specification part may still name one of those objects.
        CommonBlockObjectsScope common_block_objects(*this, x.m_items, x.n_items);
        for (size_t i=0; i<x.n_items; i++) {
            if (AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Statement)) {
                if (!AST::is_a<AST::Format_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::Entry_t>(*x.m_items[i]) &&
                        !AST::is_a<AST::DataStmt_t>(*x.m_items[i])) {
                    seen_executable_stmt_for_ignore_tkr = true;
                }
                continue;
            }
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (is_equivalence_declaration(x.m_items[i])) continue;
            if (is_common_declaration(x.m_items[i])) continue;
            visit_item(*x.m_items[i]);
        }
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (!is_common_declaration(x.m_items[i])) continue;
            visit_item(*x.m_items[i]);
        }
        // Only the EQUIVALENCE sets connected to a common block affect what
        // a BLOCK DATA program unit provides, and those are placed in the
        // views of the blocks. Its EQUIVALENCE statements are not visited
        // otherwise, so their objects are checked here.
        complete_common_blocks(x.m_items, x.n_items);
        report_untyped_attribute_symbols();
        resolve_omp_threadprivate_vars(x.m_items, x.n_items);
        for (size_t i=0; i<x.n_items; i++) {
            if (!is_equivalence_declaration(x.m_items[i])) continue;
            AST::Declaration_t *d = AST::down_cast<AST::Declaration_t>(x.m_items[i]);
            try {
                for (size_t j = 0; j < d->n_attributes; j++) {
                    if (AST::is_a<AST::AttrEquivalence_t>(*d->m_attributes[j])) {
                        check_equivalence_objects(*AST::down_cast<
                            AST::AttrEquivalence_t>(d->m_attributes[j]));
                    }
                }
            } catch (SemanticAbort &e) {
                if (!compiler_options.continue_compilation) throw e;
            }
        }

        // The DATA statements give the initial values of the variables of
        // this scope. A BLOCK DATA has no body to run, so the assignments
        // the visitor also builds for them are dropped.
        validate_pending_contiguous();
        Vec<ASR::stmt_t*> block_data_body;
        block_data_body.reserve(al, x.n_items);
        CurrentBodyScope body_scope(*this, &block_data_body, current_scope);
        in_block_data = true;
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Statement)) continue;
            visit_item(*x.m_items[i]);
        }
        in_block_data = false;

        block_data->m_dependencies = current_module_dependencies.p;
        block_data->n_dependencies = current_module_dependencies.size();
        current_scope = parent_scope;
        current_module_dependencies = saved_module_dependencies;
        is_global_save_enabled = is_global_save_enabled_copy;
        explicit_save_symbols = explicit_save_symbols_copy;
        if (compiler_options.implicit_typing) {
            implicit_dictionary.clear();
        }
    }

    void add_custom_operator(
            std::pair<const std::string, std::vector<std::pair<std::string, Location>>> &proc,
            ASR::accessType access) {
        Str s;

        // Append "~~" to the begining of any custom defined operator
        std::string new_operator_name = update_custom_op_name(proc.first);

        s.from_str_view(new_operator_name);
        char *generic_name = s.c_str(al);
        Vec<ASR::symbol_t*> symbols;
        symbols.reserve(al, proc.second.size());
        // Location for the CustomOperator symbol itself: use the first
        // procedure's location (a fallback default is used only if the
        // interface had no procedures at all, which should not normally
        // happen).
        Location op_loc = proc.second.empty() ? Location() : proc.second[0].second;
        for (auto &pname_loc : proc.second) {
            const std::string &pname = pname_loc.first;
            const Location &loc = pname_loc.second;
            Str s;
            s.from_str_view(pname);
            char *name = s.c_str(al);
            ASR::symbol_t *x = current_scope->resolve_symbol(to_lower(name));
            if (!x) {
                diag.add(Diagnostic(
                    "Symbol '" + pname + "' not declared",
                    Level::Error, Stage::Semantic, {
                        Label("", {loc})
                    }));
                if (!compiler_options.continue_compilation) throw SemanticAbort();
                continue;
            }
            if (!check_specific_explicit_interface(x, pname, loc)) continue;
            symbols.push_back(al, x);
        }
        LCOMPILERS_ASSERT(strlen(generic_name) > 0);
        ASR::symbol_t *existing = current_scope->get_symbol(generic_name);
        append_accessible_custom_operator_procs(existing, symbols);
        if (existing == nullptr && current_scope->parent != nullptr
                && current_scope->asr_owner != nullptr
                && ASR::is_a<ASR::symbol_t>(*current_scope->asr_owner)
                && ASR::is_a<ASR::Function_t>(
                    *ASR::down_cast<ASR::symbol_t>(current_scope->asr_owner))) {
            // An operator interface block in a procedure extends the operator
            // of its host.
            ASR::symbol_t *host = current_scope->parent->resolve_symbol(
                generic_name);
            if (host != nullptr && ASR::is_a<ASR::CustomOperator_t>(
                    *ASRUtils::symbol_get_past_external(host))) {
                ASR::CustomOperator_t *cop = ASR::down_cast<ASR::CustomOperator_t>(
                    ASRUtils::symbol_get_past_external(host));
                for (size_t i = 0; i < cop->n_procs; i++) {
                    ASR::symbol_t *s = accessible_generic_specific(
                        cop->m_procs[i], new_operator_name, op_loc);
                    if (s != nullptr) {
                        symbols.push_back(al, s);
                    }
                }
            }
        }
        ASR::asr_t *v = ASR::make_CustomOperator_t(al, op_loc, current_scope,
                            generic_name, symbols.p, symbols.size(), access);
        current_scope->add_or_overwrite_symbol(new_operator_name, ASR::down_cast<ASR::symbol_t>(v));
    }

    // If the operator `existing` is already accessible in the scope, include its procedures
    // into the `CustomOperator` symbol that we overwrite it with.
    void append_accessible_custom_operator_procs(ASR::symbol_t *existing,
            Vec<ASR::symbol_t*> &symbols) {
        if (existing == nullptr || !ASR::is_a<ASR::CustomOperator_t>(*existing)) {
            return;
        }
        ASR::CustomOperator_t* cop = ASR::down_cast<ASR::CustomOperator_t>(existing);
        for (size_t i = 0; i < cop->n_procs; i++) {
            symbols.push_back(al, cop->m_procs[i]);
        }
    }

    // The specific procedures of one operator, grouped by the scope of the
    // interface block that names them, in the order the scopes were seen.
    std::vector<std::pair<SymbolTable*, std::vector<std::pair<std::string, Location>>>>
            group_specifics_by_scope(const std::vector<GenericSpecific> &specifics) {
        std::vector<std::pair<SymbolTable*,
            std::vector<std::pair<std::string, Location>>>> groups;
        for (auto &specific : specifics) {
            auto it = std::find_if(groups.begin(), groups.end(),
                [&](const auto &group) { return group.first == specific.scope; });
            if (it == groups.end()) {
                groups.push_back({specific.scope, {}});
                it = groups.end() - 1;
            }
            it->second.push_back({specific.name, specific.loc});
        }
        return groups;
    }

    // Builds the pending operators, both intrinsic (`operator(+)`) and
    // defined (`operator(.op.)`). They are pending until the end of the
    // enclosing module, program or template, so this includes the interface
    // blocks of its procedures. Blocks for the same operator in different scopes declare
    // different operators, so each operator is built in the scope of its
    // blocks, where their specific procedures are resolved (such as a
    // procedure's dummy procedures).
    void add_overloaded_procedures() {
        SymbolTable *current_scope_copy = current_scope;
        for (auto *op_procs : {&overloaded_op_procs, &defined_op_procs}) {
            for (auto &[op, specifics] : *op_procs) {
                for (auto &[scope, procs] : group_specifics_by_scope(specifics)) {
                    current_scope = scope;
                    std::pair<const std::string,
                        std::vector<std::pair<std::string, Location>>> scope_procs = {op, procs};
                    add_custom_operator(scope_procs, ASR::accessType::Public);
                }
            }
            op_procs->clear();
        }
        current_scope = current_scope_copy;
    }

    void add_assignment_procedures() {
        if( assgn_proc_names_locations.empty() ) {
            return ;
        }
        bool any_error = false;
        std::vector<std::pair<std::string, Location>> assgn_proc_names;
        assgn_proc_names.reserve(assgn_proc_names_locations.size());
        for (const auto &name_loc : assgn_proc_names_locations) {
            ASR::symbol_t *sym = current_scope->resolve_symbol(to_lower(name_loc.first));
            if (!sym) {
                diag.add(Diagnostic(
                    "Assignment procedure `" + name_loc.first + "` not found",
                    Level::Error, Stage::Semantic,
                    {Label("", {name_loc.second})}
                ));
                any_error = true;
                if (!compiler_options.continue_compilation) throw SemanticAbort();
                continue;
            }
            assgn_proc_names.push_back(name_loc);
            sym = ASRUtils::symbol_get_past_external(sym);
            // Must be a subroutine
            if (!ASR::is_a<ASR::Function_t>(*sym)) {
                diag.add(Diagnostic(
                    "Defined assignment procedure must be a subroutine",
                    Level::Error, Stage::Semantic,
                    {Label("", {sym->base.loc})}
                ));
                any_error = true;
                if (!compiler_options.continue_compilation) throw SemanticAbort();
                continue;
            }
            ASR::Function_t *f = ASR::down_cast<ASR::Function_t>(sym);

            if (f->m_return_var != nullptr) {
                diag.add(Diagnostic(
                    "Defined assignment procedure must not return a value",
                    Level::Error, Stage::Semantic,
                    {Label("", {sym->base.loc})}
                ));
                any_error = true;
                if (!compiler_options.continue_compilation) throw SemanticAbort();
                continue;
            }
            if (f->n_args != 2) {
                diag.add(Diagnostic(
                    "Defined assignment procedure must have exactly two arguments",
                    Level::Error, Stage::Semantic,
                    {Label("", {sym->base.loc})}
                ));
                any_error = true;
                if (!compiler_options.continue_compilation) throw SemanticAbort();
                continue;
            }
            ASR::Var_t *lhs_var = ASR::down_cast<ASR::Var_t>(f->m_args[0]);
            ASR::Var_t *rhs_var = ASR::down_cast<ASR::Var_t>(f->m_args[1]);

            ASR::Variable_t *lhs =
                ASR::down_cast<ASR::Variable_t>(
                    ASRUtils::symbol_get_past_external(lhs_var->m_v));
            ASR::Variable_t *rhs =
                ASR::down_cast<ASR::Variable_t>(
                    ASRUtils::symbol_get_past_external(rhs_var->m_v));
            // Intent of LHS must be Out/InOut and RHS must be In
            if (!(lhs->m_intent == ASR::intentType::Out ||
                lhs->m_intent == ASR::intentType::InOut)) {
                diag.add(Diagnostic(
                    "First argument of defined assignment must have INTENT(OUT) or INTENT(INOUT)",
                    Level::Error, Stage::Semantic,
                    {Label("", {sym->base.loc})}
                ));
                any_error = true;
                if (!compiler_options.continue_compilation) throw SemanticAbort();
                continue;
            }
            if (rhs->m_intent != ASR::intentType::In) {
                diag.add(Diagnostic(
                    "Second argument of defined assignment must have INTENT(IN)",
                    Level::Error, Stage::Semantic,
                    {Label("", {sym->base.loc})}
                ));
                any_error = true;
                if (!compiler_options.continue_compilation) throw SemanticAbort();
                continue;
            }
        }
        if(!any_error) {
            std::pair<const std::string, std::vector<std::pair<std::string, Location>>>
                proc = {"~assign", assgn_proc_names};

            ASR::accessType access = assgn.count(current_scope)
                ? assgn[current_scope] : dflt_access;
            add_custom_operator(proc, access);
        }
        assgn_proc_names_locations.clear();
    }

    // Whether `outer` is `scope` or one of its enclosing scopes.
    static bool is_enclosing_scope(SymbolTable *outer, SymbolTable *scope) {
        for (SymbolTable *t = scope; t != nullptr; t = t->parent) {
            if (t == outer) return true;
        }
        return false;
    }

    // An external procedure has no explicit interface outside its own subprogram.
    bool check_specific_explicit_interface(ASR::symbol_t *specific,
            const std::string &name, const Location &loc) {
        if (!ASR::is_a<ASR::Function_t>(*specific)) return true;
        ASR::Function_t *f = ASR::down_cast<ASR::Function_t>(specific);
        if (!ASRUtils::is_tu_scope(ASRUtils::symbol_parent_symtab(specific))
                || is_enclosing_scope(f->m_symtab, current_scope)) {
            return true;
        }
        diag.add(Diagnostic(
            "external procedure '" + name + "' needs an explicit interface "
            "to be named in an interface block",
            Level::Error, Stage::Semantic, {
                Label("add an interface body for '" + name
                    + "', or define it in a module", {loc})
            }));
        if (!compiler_options.continue_compilation) throw SemanticAbort();
        return false;
    }

    // The specific procedure `specific` of the generic interface
    // `generic_name` declared in another scope, as accessible from the current
    // scope, or nullptr if it is not accessible.
    ASR::symbol_t *accessible_generic_specific(ASR::symbol_t *specific,
            const std::string &generic_name, const Location &loc) {
        ASR::symbol_t *target = ASRUtils::symbol_get_past_external(specific);
        std::string specific_name = ASRUtils::symbol_name(specific);
        // The extended generic keeps exactly the specifics of
        // the host generic: a name visible from this scope is
        // used only if it is the same procedure, since a
        // local entity may shadow the host specific.
        ASR::symbol_t *s = current_scope->resolve_symbol(specific_name);
        if (s != nullptr && ASRUtils::symbol_get_past_external(s) == target) {
            return s;
        }
        // A specific declared in an enclosing scope (the host
        // of a procedure-local generic) whose name is shadowed
        // here is referenced directly.
        if (is_enclosing_scope(ASRUtils::symbol_parent_symtab(specific),
                current_scope)) {
            return specific;
        }
        // Otherwise import it from its module, under a
        // unique name if its own name is visible here, so
        // that the import does not hide another entity.
        ASR::Module_t *m = ASRUtils::get_sym_module(target);
        if (m == nullptr) {
            diag.add(Diagnostic(
                "specific procedure '" + specific_name
                + "' of generic interface '"
                + generic_name + "' is not accessible",
                Level::Error, Stage::Semantic, {
                    Label("", {loc})
                }));
            if (!compiler_options.continue_compilation) {
                throw SemanticAbort();
            }
            return nullptr;
        }
        std::string target_name = ASRUtils::symbol_name(target);
        std::string local_name = target_name;
        if (current_scope->resolve_symbol(local_name) != nullptr) {
            local_name = current_scope->get_unique_name(
                "1_" + std::string(m->m_name) + "_"
                + target_name, false);
        }
        Str local_str;
        local_str.from_str_view(local_name);
        ASR::symbol_t *ep_s = ASR::down_cast<ASR::symbol_t>(
            ASR::make_ExternalSymbol_t(
                al, target->base.loc, current_scope,
                local_str.c_str(al), target, m->m_name,
                nullptr, 0, s2c(al, target_name),
                dflt_access));
        current_scope->add_symbol(local_name, ep_s);
        return ep_s;
    }

    // The procedures left without some dummy arguments by an error.
    std::set<SymbolTable*> incomplete_procedures;

    // A specific procedure of a generic and its passed-object dummy (or -1).
    struct GenericCandidate {
        std::string name;
        Location loc;
        ASR::Function_t *f;
        int64_t pass;
    };

    // The dummy arguments of `f` without the passed-object one, if each is
    // a data object that the C1514 check can decide about: of intrinsic type
    // or of a nonsequence derived type without type parameters, neither
    // assumed-rank nor unlimited polymorphic, nor a scalar without INTENT
    // that `f` references as a procedure (it may still become a dummy
    // procedure in the body visitor).
    bool generic_dummies(const GenericCandidate &c,
            std::vector<ASR::Variable_t*> &dummies) {
        if (incomplete_procedures.count(c.f->m_symtab)) return false;
        auto refs = procedure_references.find(c.f->m_symtab->counter);
        for (size_t i = 0; i < c.f->n_args; i++) {
            ASR::symbol_t *s = c.f->m_args[i] && ASR::is_a<ASR::Var_t>(*c.f->m_args[i])
                ? ASRUtils::symbol_get_past_external(
                    ASR::down_cast<ASR::Var_t>(c.f->m_args[i])->m_v) : nullptr;
            if (!s || !ASR::is_a<ASR::Variable_t>(*s)) return false;
            ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(s);
            ASR::ttype_t *t = ASRUtils::extract_type(v->m_type);
            ASR::symbol_t *d = v->m_type_declaration
                ? ASRUtils::symbol_get_past_external(v->m_type_declaration) : nullptr;
            bool known = ASR::is_a<ASR::StructType_t>(*t)
                ? d && ASR::is_a<ASR::Struct_t>(*d)
                    && !ASRUtils::is_unlimited_polymorphic_type(t)
                : ASR::is_a<ASR::Integer_t>(*t) || ASR::is_a<ASR::Real_t>(*t)
                    || ASR::is_a<ASR::Complex_t>(*t) || ASR::is_a<ASR::Logical_t>(*t)
                    || ASR::is_a<ASR::String_t>(*t);
            // Type parameters can also come from a parent type.
            for (ASR::Struct_t *st = known && ASR::is_a<ASR::StructType_t>(*t)
                    ? ASR::down_cast<ASR::Struct_t>(d) : nullptr; st && known;
                    st = st->m_parent ? ASR::down_cast<ASR::Struct_t>(
                        ASRUtils::symbol_get_past_external(st->m_parent)) : nullptr) {
                known = st->n_kind_params == 0 && !st->m_is_sequence
                    && st->m_abi != ASR::abiType::BindC;
            }
            if (!known || std::string(v->m_name) == "__lfortran_alt_ret"
                    || ASRUtils::is_assumed_rank_array(v->m_type)
                    || (v->m_intent == ASRUtils::intent_unspecified
                        && !ASRUtils::is_array(v->m_type)
                        && refs != procedure_references.end()
                        && refs->second.count(v->m_name))) {
                return false;
            }
            if ((int64_t)i != c.pass) dummies.push_back(v);
        }
        return true;
    }

    // Whether the dummy data object `a` is TKR compatible with `b` (F2018
    // 15.5.2.4), both accepted by generic_dummies().
    static bool generic_tkr_compatible(ASR::Variable_t *a, ASR::Variable_t *b) {
        bool ign_type = ASRUtils::ignore_tkr_type(a) || ASRUtils::ignore_tkr_type(b);
        bool ign_kind = ASRUtils::ignore_tkr_kind(a) || ASRUtils::ignore_tkr_kind(b);
        bool ign_rank = ASRUtils::ignore_tkr_rank(a) || ASRUtils::ignore_tkr_rank(b);
        ASR::ttype_t *ta = ASRUtils::extract_type(a->m_type);
        ASR::ttype_t *tb = ASRUtils::extract_type(b->m_type);
        if (!ign_rank && ASRUtils::extract_n_dims_from_ttype(
                a->m_type) != ASRUtils::extract_n_dims_from_ttype(b->m_type)) {
            return false;
        }
        if (ign_type) {
            if (!ign_kind && ta->type == tb->type && !ASR::is_a<ASR::StructType_t>(*ta)) {
                return ASRUtils::extract_kind_from_ttype_t(ta)
                    == ASRUtils::extract_kind_from_ttype_t(tb);
            }
            return true;
        }
        if (ta->type != tb->type) {
            return false;
        }
        if (!ASR::is_a<ASR::StructType_t>(*ta)) {
            return ign_kind || ASRUtils::extract_kind_from_ttype_t(ta)
                == ASRUtils::extract_kind_from_ttype_t(tb);
        }
        ASR::Struct_t *da = ASR::down_cast<ASR::Struct_t>(
            ASRUtils::symbol_get_past_external(a->m_type_declaration));
        ASR::Struct_t *db = ASR::down_cast<ASR::Struct_t>(
            ASRUtils::symbol_get_past_external(b->m_type_declaration));
        return da == db || (ASRUtils::is_class_type(ta)
            && ASRUtils::is_parent(da, db));
    }

    // F2018 15.4.3.4.5: an allocatable dummy and a pointer dummy are
    // distinguishable only when the pointer does not have INTENT(IN). An
    // INTENT(IN) pointer may be associated with an allocatable target, so
    // that pair does not make two specific procedures distinguishable.
    static bool generic_distinguishable(ASR::Variable_t *a, ASR::Variable_t *b) {
        auto alloc_and_pointer_not_intent_in = [](ASR::Variable_t *alloc,
                ASR::Variable_t *ptr) {
            return ASRUtils::is_allocatable(alloc->m_type)
                && ASRUtils::is_pointer(ptr->m_type)
                && ptr->m_intent != ASR::intentType::In;
        };
        return alloc_and_pointer_not_intent_in(a, b)
            || alloc_and_pointer_not_intent_in(b, a)
            || (!generic_tkr_compatible(a, b) && !generic_tkr_compatible(b, a));
    }

    // Whether the counting rule or the position rule of F2018 C1514 holds
    // for `one` against `other` (their dummy arguments without the
    // passed-object ones). For the counting rule, the dummy data object X is
    // taken from either, which makes more procedures distinguishable.
    static bool generic_counting_or_position_rule(const std::vector<ASR::Variable_t*> &one,
            const std::vector<ASR::Variable_t*> &other) {
        auto optional = [](ASR::Variable_t *v) {
            return v->m_presence == ASR::presenceType::Optional;
        };
        for (const std::vector<ASR::Variable_t*> *xs : {&one, &other}) {
            for (ASR::Variable_t *x : *xs) {
                auto n_compatible = std::count_if(one.begin(), one.end(),
                    [&](ASR::Variable_t *y) {
                        return !optional(y) && generic_tkr_compatible(x, y); });
                auto n_not_distinguishable = std::count_if(other.begin(),
                    other.end(), [&](ASR::Variable_t *z) {
                        return !generic_distinguishable(x, z); });
                if (n_compatible > n_not_distinguishable) return true;
            }
        }
        // The position rule, without its name part: a nonoptional dummy argument that
        // `other` has none or a distinguishable one at the position of. Not
        // checking the name too only makes more procedures distinguishable.
        for (size_t i = 0; i < one.size(); i++) {
            if (!optional(one[i]) && (i >= other.size()
                    || generic_distinguishable(one[i], other[i]))) {
                return true;
            }
        }
        return false;
    }

    // Reports each pair of the specific procedures of the generic `generic`
    // that violates F2018 C1514. A pair is taken to be distinguishable
    // whenever generic_dummies() cannot decide.
    void check_generic_distinguishable(const std::string &generic,
            const std::vector<GenericCandidate> &specifics) {
        for (size_t j = 1; j < specifics.size(); j++) {
            for (size_t i = 0; i < j; i++) {
                const GenericCandidate &a = specifics[i], &b = specifics[j];
                std::vector<ASR::Variable_t*> da, db;
                if (a.f == b.f || (a.f->m_return_var == nullptr)
                            != (b.f->m_return_var == nullptr)
                        || !generic_dummies(a, da) || !generic_dummies(b, db)
                        || (a.pass >= 0 && b.pass >= 0 && generic_distinguishable(
                            ASRUtils::EXPR2VAR(a.f->m_args[a.pass]),
                            ASRUtils::EXPR2VAR(b.f->m_args[b.pass])))
                        || generic_counting_or_position_rule(da, db)
                        || generic_counting_or_position_rule(db, da)) {
                    continue;
                }
                std::vector<Label> labels = {Label("'" + b.name + "' is not "
                    "distinguishable from '" + a.name + "' by its arguments",
                    {b.loc})};
                if (a.loc.first != b.loc.first) {
                    labels.push_back(Label("'" + a.name + "' is specified here",
                        {a.loc}, false));
                }
                diag.add(Diagnostic("ambiguous interfaces in generic '" + generic
                    + "' for '" + a.name + "' and '" + b.name + "'",
                    Level::Error, Stage::Semantic, labels));
                if (!compiler_options.continue_compilation) {
                    throw SemanticAbort();
                }
            }
        }
    }

    // The specific bindings `bindings` of a generic binding that are bound to
    // a procedure (not deferred), and pass the object as the first dummy
    // argument or not at all (PASS(arg) is not checked).
    std::vector<GenericCandidate> generic_binding_specifics(
            const Vec<ASR::symbol_t*> &bindings) {
        std::vector<GenericCandidate> specifics;
        for (ASR::symbol_t *binding : bindings) {
            if (!ASR::is_a<ASR::StructMethodDeclaration_t>(*binding)) continue;
            ASR::StructMethodDeclaration_t *d
                = ASR::down_cast<ASR::StructMethodDeclaration_t>(binding);
            ASR::symbol_t *p = d->m_proc && !d->m_is_deferred
                ? ASRUtils::symbol_get_past_external(d->m_proc) : nullptr;
            if (p && ASR::is_a<ASR::Function_t>(*p) && !is_pending_proc_placeholder(p)
                    && (d->m_is_nopass || (!d->m_self_argument
                        && ASR::down_cast<ASR::Function_t>(p)->n_args > 0))) {
                specifics.push_back({d->m_name, binding->base.loc,
                    ASR::down_cast<ASR::Function_t>(p), d->m_is_nopass ? -1 : 0});
            }
        }
        return specifics;
    }

    void add_generic_procedures() {
        register_implements_initializers();
        check_type_initializers();
        // Interface blocks of the same name in different scopes declare
        // different generic interfaces: build one in each of those scopes.
        std::vector<std::pair<std::string, std::vector<GenericSpecific>>> generics;
        for (auto &proc : generic_procedures) {
            for (auto &specific : proc.second) {
                auto it = std::find_if(generics.begin(), generics.end(),
                    [&](const std::pair<std::string, std::vector<GenericSpecific>> &g) {
                        return g.first == proc.first
                            && g.second[0].scope == specific.scope;
                    });
                if (it == generics.end()) {
                    generics.push_back({proc.first, {specific}});
                } else {
                    it->second.push_back(specific);
                }
            }
        }
        SymbolTable *current_scope_copy = current_scope;
        for (auto &proc : generics) {
            current_scope = proc.second[0].scope;
            Location loc;
            loc.first = 1;
            loc.last = 1;
            Vec<ASR::symbol_t*> symbols;
            symbols.reserve(al, proc.second.size());
            bool any_error = false;
            for (auto &pname : proc.second) {
                std::string name = to_lower(pname.name);
                // A specific procedure declared in this scope under the name
                // of a generic interface is stored with the genericprocedure
                // suffix, see the comment where the suffix is added. That
                // generic interface is not necessarily the one being built
                // here, so always look for the suffixed name first.
                ASR::symbol_t *x = current_scope->resolve_symbol(
                    name + ASRUtils::genericprocedure_suffix);
                if (!x) {
                    // Otherwise it keeps its plain name, e.g. it comes from
                    // another scope (it is use associated). The generic
                    // interface being built is not a candidate for itself.
                    x = current_scope->resolve_symbol(name);
                    if (name == proc.first && x &&
                            ASR::is_a<ASR::GenericProcedure_t>(
                                *ASRUtils::symbol_get_past_external(x))) {
                        x = nullptr;
                    }
                }
                if (!x) {
                    diag.add(Diagnostic(
                        "Symbol '" + pname.name + "' not declared",
                        Level::Error, Stage::Semantic, {
                            Label("", {pname.loc})
                        }));
                    if (!compiler_options.continue_compilation) throw SemanticAbort();
                    any_error = true;
                    continue;
                }
                if (!check_specific_explicit_interface(x, pname.name, pname.loc)) {
                    any_error = true;
                    continue;
                }
                symbols.push_back(al, x);
            }
            if (any_error) continue;
            std::vector<GenericCandidate> specifics;
            for (size_t i = 0; i < symbols.size(); i++) {
                ASR::symbol_t *f = ASRUtils::symbol_get_past_external(symbols[i]);
                if (ASR::is_a<ASR::Function_t>(*f)) {
                    specifics.push_back({proc.second[i].name, proc.second[i].loc,
                        ASR::down_cast<ASR::Function_t>(f), -1});
                }
            }
            check_generic_distinguishable(proc.first, specifics);
            std::string sym_name_str = proc.first;
            if( current_scope->get_symbol(proc.first) != nullptr ) {
                ASR::symbol_t* der_type_name = current_scope->get_symbol(proc.first);
                // A use-associated derived type keeps its name as well: the
                // generic interface extends its structure constructor.
                if( der_type_name->type == ASR::symbolType::Struct ||
                    der_type_name->type == ASR::symbolType::Function ||
                    ASR::is_a<ASR::Struct_t>(
                        *ASRUtils::symbol_get_past_external(der_type_name)) ) {
                    sym_name_str = "~" + proc.first;
                }
            }
            Str s;
            s.from_str_view(sym_name_str);
            char *generic_name = s.c_str(al);
            if (current_scope->resolve_symbol(generic_name)) {
                // Check for ExternalSymbol (GenericProcedure)
                ASR::symbol_t *sym = ASRUtils::symbol_get_past_external(
                    current_scope->resolve_symbol(generic_name));
                if(ASR::is_a<ASR::GenericProcedure_t>(*sym)) {
                    ASR::GenericProcedure_t *gp
                        = ASR::down_cast<ASR::GenericProcedure_t>(sym);
                    for (size_t i=0; i < gp->n_procs; i++) {
                        ASR::symbol_t *s = accessible_generic_specific(
                            gp->m_procs[i], proc.first, sym->base.loc);
                        if (s != nullptr) {
                            symbols.push_back(al, s);
                        }
                    }
                }
            }
            auto access = ASR::accessType::Public;
            auto initializers = initializer_access.find(current_scope);
            if (initializers != initializer_access.end() &&
                    initializers->second.count(proc.first)) {
                access = initializers->second.at(proc.first);
            }
            ASR::asr_t *v = ASR::make_GenericProcedure_t(al, loc,
                current_scope, generic_name,
                symbols.p, symbols.size(), access);
            current_scope->add_or_overwrite_symbol(sym_name_str, ASR::down_cast<ASR::symbol_t>(v));
            check_generic_specifics_distinguishable(proc.first, symbols.p, symbols.size(),
                [&](size_t j) {
                    return j < proc.second.size() ? proc.second[j].loc
                        : symbols[j]->base.loc;
                }, sym_name_str[0] == '~' && ASR::is_a<ASR::Struct_t>(
                    *current_scope->get_symbol(proc.first)));
        }
        current_scope = current_scope_copy;
        generic_procedures.clear();
        initializer_access.clear();
    }

    /* 
        Evaluate call expressions to genericProcedures that's used in variable declaration.
        e.g : `integer :: arr(generic_proc(),10)` OR Character(len=len_generic()) :: char
    */
    void evaluate_postponed_calls_to_genericProcedure(){
        if(!generic_procedures.empty()){
            throw LCompilersException("generic_procedures should be resolved"
                "before evaluating calls to genericProcedure");
        }
        for(auto &[expr_holder, symtable, funcCall, var_name, CheckFunc] :postponed_genericProcedure_calls_vec){
            // Set current scope
            SymbolTable* current_scope_copy = current_scope;
            current_scope = symtable;

            // Resolve AST node + set it in the holder.
            bool in_subroutine_or_function_copy{in_Subroutine}; in_Subroutine = true;
            SetChar current_function_dependencies_copy = current_function_dependencies;
            current_function_dependencies.clear(al);
            ASR::expr_t* call = nullptr;
            try {
                visit_expr(*funcCall);
                call = ASRUtils::EXPR(tmp); tmp=nullptr;
                *expr_holder = call;
                // Invoke the call to the CheckFunc
                if( CheckFunc ) CheckFunc(call);
            } catch (SemanticAbort &) {
                current_scope = current_scope_copy;
                in_Subroutine = in_subroutine_or_function_copy;
                current_function_dependencies = current_function_dependencies_copy;
                throw;
            }
            in_Subroutine = in_subroutine_or_function_copy;

            LCOMPILERS_ASSERT(
                ASR::is_a<ASR::symbol_t>(*current_scope->asr_owner) &&
                ASR::is_a<ASR::Function_t>(*(ASR::symbol_t*)current_scope->asr_owner))

            // Correct the Type in FunctionType + replace with FunctionParam
            ASR::Function_t* func =ASR::down_cast2<ASR::Function_t>(current_scope->asr_owner);
            ASR::FunctionType_t* func_type = ASR::down_cast<ASR::FunctionType_t>(func->m_function_signature);
            ASR::symbol_t* sym_to_variable = current_scope->get_symbol(to_lower(std::string(var_name)));
            LCOMPILERS_ASSERT(ASR::is_a<ASR::Variable_t>(*sym_to_variable))
            ASR::Variable_t* variable = ASR::down_cast<ASR::Variable_t>(sym_to_variable);
            set_postponed_explicit_shape_physical_type(variable);
            if(variable->m_intent == ASRUtils::intent_return_var) {
                ASRUtils::ReplaceWithFunctionParamVisitor replacer(al, func->m_args, func->n_args);
                func_type->m_return_var_type = replacer.replace_args_with_FunctionParam(
                            variable->m_type, current_scope);
            } else {
                for(size_t i = 0; i < func->n_args; i++){ 
                    // Compare symbols: a dummy procedure argument is a Var
                    // referring to a Function, not a Variable.
                    if(ASR::is_a<ASR::Var_t>(*func->m_args[i]) &&
                       ASR::down_cast<ASR::Var_t>(func->m_args[i])->m_v == sym_to_variable){
                        ASRUtils::ReplaceWithFunctionParamVisitor replacer(al, func->m_args, func->n_args);
                        func_type->m_arg_types[i] = replacer.replace_args_with_FunctionParam(
                                    variable->m_type, current_scope);
                        break;
                    }
                }
            }

            // Add called function as dependency to Variable node.
            SetChar var_dep;var_dep.reserve(al,0);
            ASRUtils::collect_variable_dependencies(al, var_dep, variable->m_type, nullptr, variable->m_value);
            variable->m_dependencies = var_dep.p;
            variable->n_dependencies = var_dep.n;

            // expr_holder may resolve to non-FunctionCall nodes (e.g.
            // StructInstanceMember for type-bound member access in dimension
            // expressions), so we guard instead of asserting FunctionCall_t.
            if (ASR::is_a<ASR::FunctionCall_t>(*call)) {
                ASR::FunctionCall_t* func_call = ASR::down_cast<ASR::FunctionCall_t>(call);
                if(((ASR::symbol_t*)current_scope->asr_owner) == func_call->m_name){
                    diag.add(diag::Diagnostic(
                        "Variable declaration is calling its function scope recursively",
                        diag::Level::Warning, diag::Stage::Semantic, {
                            diag::Label("", {func_call->base.base.loc})}));
                }

                if (!ASR::is_a<ASR::ExternalSymbol_t>(*func_call->m_name)) {
                    SetChar func_dep;
                    func_dep.from_pointer_n_copy(al, func->m_dependencies, func->n_dependencies);
                    func_dep.push_back(al, ASRUtils::symbol_name(func_call->m_name));
                    func->m_dependencies = func_dep.p;
                    func->n_dependencies = func_dep.n;
                }
            }
            if (current_function_dependencies.size() > 0) {
                SetChar func_dep;
                func_dep.from_pointer_n_copy(al, func->m_dependencies, func->n_dependencies);
                for (size_t i = 0; i < current_function_dependencies.size(); i++) {
                    if (std::string(current_function_dependencies[i]) != std::string(func->m_name)) {
                        func_dep.push_back(al, current_function_dependencies[i]);
                    }
                }
                func->m_dependencies = func_dep.p;
                func->n_dependencies = func_dep.n;
            }
            current_function_dependencies = current_function_dependencies_copy;

            // Revert current scope
            current_scope = current_scope_copy;
        }
        // Clear the delayed generic procedure calls
        postponed_genericProcedure_calls_vec.clear();
    }

    ASR::symbol_t* resolve_type_bound_proc_in_parent_chain(
            ASR::Struct_t *clss, const std::string &proc_name) {
        ASR::Struct_t *curr = clss;
        while (curr != nullptr) {
            ASR::symbol_t *proc_sym = curr->m_symtab->get_symbol(proc_name);
            if (proc_sym != nullptr) {
                return proc_sym;
            }
            if (curr->m_parent == nullptr) {
                break;
            }
            ASR::symbol_t *parent_sym
                = ASRUtils::symbol_get_past_external(curr->m_parent);
            LCOMPILERS_ASSERT(ASR::is_a<ASR::Struct_t>(*parent_sym));
            curr = ASR::down_cast<ASR::Struct_t>(parent_sym);
        }
        return nullptr;
    }

    // The binding `proc_name` of `clss`; an inherited one is copied into `clss` for codegen.
    ASR::symbol_t* resolve_and_copy_type_bound_proc(
            ASR::Struct_t *clss, const std::string &proc_name) {
        ASR::symbol_t *proc_sym = resolve_type_bound_proc_in_parent_chain(clss, proc_name);
        if (proc_sym == nullptr || ASRUtils::symbol_parent_symtab(proc_sym) == clss->m_symtab) {
            return proc_sym;
        }
        LCOMPILERS_ASSERT(ASR::is_a<ASR::StructMethodDeclaration_t>(*proc_sym));
        ASR::StructMethodDeclaration_t *parent_decl
            = ASR::down_cast<ASR::StructMethodDeclaration_t>(proc_sym);
        std::string local_name = ASRUtils::symbol_name(proc_sym);
        ASR::symbol_t *local_sym = clss->m_symtab->get_symbol(local_name);
        if (local_sym == nullptr) {
            ASR::symbol_t *proc = ASRUtils::import_symbol(al, parent_decl->m_proc,
                clss->m_symtab->parent, ASR::accessType::Private, "1_");
            ASRUtils::insert_module_dependency(proc, al, current_module_dependencies);
            local_sym = ASR::down_cast<ASR::symbol_t>(ASR::make_StructMethodDeclaration_t(
                al, proc_sym->base.loc, clss->m_symtab,
                parent_decl->m_name, parent_decl->m_self_argument,
                parent_decl->m_proc_name, proc,
                parent_decl->m_abi, parent_decl->m_is_deferred,
                parent_decl->m_is_nopass, parent_decl->m_access,
                parent_decl->m_dispatch_proc));
            clss->m_symtab->add_symbol(local_name, local_sym);
        }
        return local_sym;
    }

    void sync_pdt_specialization_symbols(ASR::Struct_t* template_struct,
        SymbolTable* enclosing_scope) {
        if (template_struct->n_kind_params == 0) {
            return;
        }

        ASRUtils::SymbolDuplicator duplicator(al);
        std::string specialization_prefix = std::string(template_struct->m_name) + "_";
        for (auto& item : enclosing_scope->get_scope()) {
            ASR::symbol_t* candidate_sym = ASRUtils::symbol_get_past_external(item.second);
            if (!candidate_sym || !ASR::is_a<ASR::Struct_t>(*candidate_sym)) {
                continue;
            }

            ASR::Struct_t* specialization = ASR::down_cast<ASR::Struct_t>(candidate_sym);
            if (specialization == template_struct ||
                !startswith(std::string(specialization->m_name), specialization_prefix)) {
                continue;
            }

            for (auto& member : template_struct->m_symtab->get_scope()) {
                if (specialization->m_symtab->get_symbol(member.first) != nullptr ||
                    ASR::is_a<ASR::Variable_t>(*member.second)) {
                    continue;
                }
                duplicator.duplicate_symbol(member.second, specialization->m_symtab);
            }
        }
    }

    void add_generic_class_procedures() {
        for (auto &proc : generic_class_procedures) {
            Location loc;
            loc.first = 1;
            loc.last = 1;
            ASR::symbol_t* proc_sym = current_scope->get_symbol(proc.first);
            
            // if it's an ExternalSymbol, we don't need do anything in the
            // current translation unit, as it needs to be handled in
            // from where it's imported from
            if (ASR::is_a<ASR::ExternalSymbol_t>(*proc_sym)) continue;

            ASR::Struct_t *clss = ASR::down_cast<ASR::Struct_t>(proc_sym);
            for (auto &pname : proc.second) {
                Vec<ASR::symbol_t*> cand_procs;
                cand_procs.reserve(al, pname.second.size());
                for( std::string &cand_proc: pname.second ) {
                    ASR::symbol_t *cand_proc_sym = resolve_and_copy_type_bound_proc(clss, cand_proc);
                    if (cand_proc_sym != nullptr) {
                        cand_procs.push_back(al, cand_proc_sym);
                    } else {
                        diag.add(diag::Diagnostic(
                            cand_proc + " doesn't exist inside " + proc.first + " type",
                            diag::Level::Error, diag::Stage::Semantic, {
                                diag::Label("", {loc})}));
                        throw SemanticAbort();
                    }
                }
                if (!startswith(pname.first, "~")) {
                    check_generic_distinguishable(pname.first,
                        generic_binding_specifics(cand_procs));
                }
                Str s;
                s.from_str_view(pname.first);
                char *generic_name = s.c_str(al);
                ASR::asr_t *v = nullptr;

                // Check for GenericOperator
                bool operator_found = false;
                for (auto &[key, value]: intrinsic2str) {
                    if (value == pname.first && pname.first.size() > 0) {
                        operator_found  = true;
                    }
                }
                if ( operator_found || startswith(pname.first, "~def_op~") ) {
                    // GenericOperator and GenericDefinedOperator
                    LCOMPILERS_ASSERT(strlen(generic_name) > 0);
                    v = ASR::make_CustomOperator_t(al, loc, clss->m_symtab,
                        generic_name, cand_procs.p, cand_procs.size(),
                        ASR::accessType::Public);
                } else if( pname.first == "~assign" ) {
                    LCOMPILERS_ASSERT(strlen(generic_name) > 0);
                    v = ASR::make_CustomOperator_t(al, loc, clss->m_symtab,
                        generic_name, cand_procs.p, cand_procs.size(),
                        ASR::accessType::Public);
                } else {
                    LCOMPILERS_ASSERT(strlen(generic_name) > 0);
                    ASR::accessType access = ASR::accessType::Public;
                    auto dt_access = generic_class_procedure_access.find(proc.first);
                    if (dt_access != generic_class_procedure_access.end()
                            && dt_access->second.count(pname.first)) {
                        access = dt_access->second[pname.first];
                    }
                    v = ASR::make_GenericProcedure_t(al, loc,
                        clss->m_symtab, generic_name,
                        cand_procs.p, cand_procs.size(), access);
                    check_generic_specifics_distinguishable(pname.first, cand_procs.p,
                        cand_procs.size(), [&](size_t j) {
                            return cand_procs[j]->base.loc;
                        });
                }
                ASR::symbol_t *cls_proc_sym = ASR::down_cast<ASR::symbol_t>(v);
                clss->m_symtab->add_symbol(pname.first, cls_proc_sym);
                sync_pdt_specialization_symbols(clss, current_scope);
            }
        }
        generic_class_procedures.clear();
        generic_class_procedure_access.clear();
        std::set<ASR::Struct_t*> done;
        for (auto &item : current_scope->get_scope()) {
            if (ASR::is_a<ASR::Struct_t>(*item.second)) {
                inherit_generic_class_procedures(
                    ASR::down_cast<ASR::Struct_t>(item.second), done);
            }
        }
    }

    // Merges the parent's generic bindings into `clss`, with each specific binding taken from `clss`.
    void inherit_generic_class_procedures(ASR::Struct_t *clss,
            std::set<ASR::Struct_t*> &done) {
        if (clss->m_parent == nullptr || !done.insert(clss).second) {
            return;
        }
        ASR::Struct_t *parent = ASR::down_cast<ASR::Struct_t>(
            ASRUtils::symbol_get_past_external(clss->m_parent));
        if (parent->m_symtab->parent == current_scope) {
            inherit_generic_class_procedures(parent, done);
        }
        auto generic_procs = [](ASR::symbol_t *generic) {
            if (ASR::is_a<ASR::CustomOperator_t>(*generic)) {
                ASR::CustomOperator_t *op = ASR::down_cast<ASR::CustomOperator_t>(generic);
                return std::make_pair(op->m_procs, op->n_procs);
            }
            ASR::GenericProcedure_t *gp = ASR::down_cast<ASR::GenericProcedure_t>(generic);
            return std::make_pair(gp->m_procs, gp->n_procs);
        };
        for (auto &item : parent->m_symtab->get_scope()) {
            ASR::symbol_t *parent_generic = item.second;
            if (!ASR::is_a<ASR::CustomOperator_t>(*parent_generic) &&
                    !ASR::is_a<ASR::GenericProcedure_t>(*parent_generic)) {
                continue;
            }
            ASR::symbol_t *own_generic = clss->m_symtab->get_symbol(item.first);
            if (own_generic != nullptr && own_generic->type != parent_generic->type) {
                continue;
            }
            Vec<ASR::symbol_t*> procs;
            procs.reserve(al, generic_procs(parent_generic).second);
            // Specifics are merged by the binding they denote, not by name: an
            // inherited private specific that `clss` cannot override and a new
            // binding of `clss` with its name are different bindings.
            std::set<ASR::symbol_t*> bindings;
            for (ASR::symbol_t *generic : {parent_generic, own_generic}) {
                if (generic == nullptr) {
                    continue;
                }
                auto [m_procs, n_procs] = generic_procs(generic);
                for (size_t i = 0; i < n_procs; i++) {
                    ASR::symbol_t *specific = ASRUtils::symbol_get_past_external(m_procs[i]);
                    std::string proc_name = ASRUtils::symbol_name(specific);
                    ASR::symbol_t *proc = resolve_type_bound_proc_in_parent_chain(
                        clss, proc_name);
                    // An inherited private binding that cannot be overridden
                    // in the module of `clss` is not copied into `clss`: the
                    // copy would count as declared in that module, so an
                    // extension declared there could override it.
                    bool inaccessible = proc &&
                        ASR::is_a<ASR::StructMethodDeclaration_t>(*proc) &&
                        ASRUtils::symbol_parent_symtab(proc) != clss->m_symtab &&
                        !ASRUtils::is_binding_overridable_in_extension(
                            *ASR::down_cast<ASR::StructMethodDeclaration_t>(proc),
                            &clss->base);
                    if (!inaccessible) {
                        proc = resolve_and_copy_type_bound_proc(clss, proc_name);
                    }
                    // A binding of `clss` named like the specific but not
                    // overriding it (the specific is private and not
                    // accessible here), or no binding of `clss` at all, leaves
                    // the generic with the specific, a binding of another
                    // module, imported into the module of `clss`.
                    if (proc && ASR::is_a<ASR::StructMethodDeclaration_t>(*proc) &&
                            ASR::is_a<ASR::StructMethodDeclaration_t>(*specific) &&
                            (inaccessible || !ASRUtils::binding_overrides(
                                ASR::down_cast<ASR::StructMethodDeclaration_t>(proc),
                                ASR::down_cast<ASR::StructMethodDeclaration_t>(specific)))) {
                        proc = ASRUtils::import_class_procedure(al, specific->base.loc,
                            specific, clss->m_symtab->parent);
                        if (ASR::is_a<ASR::ExternalSymbol_t>(*proc)) {
                            ASR::down_cast<ASR::ExternalSymbol_t>(proc)->m_access
                                = ASR::accessType::Private;
                            ASRUtils::insert_module_dependency(proc, al,
                                current_module_dependencies);
                        }
                    } else if (proc == nullptr
                            || !ASR::is_a<ASR::StructMethodDeclaration_t>(*proc)) {
                        proc = m_procs[i];
                    }
                    if (!bindings.insert(ASRUtils::symbol_get_past_external(proc)).second) {
                        continue;
                    }
                    procs.push_back(al, proc);
                }
            }
            if (own_generic == nullptr) {
                ASR::asr_t *v;
                if (ASR::is_a<ASR::CustomOperator_t>(*parent_generic)) {
                    v = ASR::make_CustomOperator_t(al, parent_generic->base.loc,
                        clss->m_symtab, s2c(al, item.first), procs.p, procs.size(),
                        ASR::down_cast<ASR::CustomOperator_t>(parent_generic)->m_access);
                } else {
                    v = ASR::make_GenericProcedure_t(al, parent_generic->base.loc,
                        clss->m_symtab, s2c(al, item.first), procs.p, procs.size(),
                        ASR::down_cast<ASR::GenericProcedure_t>(parent_generic)->m_access);
                }
                clss->m_symtab->add_symbol(item.first, ASR::down_cast<ASR::symbol_t>(v));
            } else if (ASR::is_a<ASR::CustomOperator_t>(*own_generic)) {
                ASR::CustomOperator_t *op = ASR::down_cast<ASR::CustomOperator_t>(own_generic);
                op->m_procs = procs.p;
                op->n_procs = procs.size();
            } else {
                ASR::GenericProcedure_t *gp = ASR::down_cast<ASR::GenericProcedure_t>(own_generic);
                gp->m_procs = procs.p;
                gp->n_procs = procs.size();
            }
        }
        sync_pdt_specialization_symbols(clss, current_scope);
    }

    bool arg_type_equal_to_class(ASR::expr_t* var_expr, ASR::symbol_t* clss_sym) {
        ASR::ttype_t* var_type = ASRUtils::expr_type(var_expr);
        // Get past pointer type if present
        var_type = ASRUtils::type_get_past_pointer(var_type);
        if (ASR::down_cast<ASR::Struct_t>(clss_sym)->m_is_sealed &&
                ASR::is_a<ASR::StructType_t>(*var_type) &&
                ASRUtils::symbol_get_past_external(
                    ASRUtils::get_struct_sym_from_struct_expr(var_expr)) == clss_sym) {
            return true;
        }
        if (ASRUtils::is_class_type(var_type)) {
            ASR::symbol_t* var_type_clss_sym = ASRUtils::symbol_get_past_external(ASRUtils::get_struct_sym_from_struct_expr(var_expr));
            while (var_type_clss_sym) {
                if (var_type_clss_sym == clss_sym ||
                    is_pdt_instantiation_of(var_type_clss_sym, clss_sym)) {
                    return true;
                }
                var_type_clss_sym = ASR::down_cast<ASR::Struct_t>(var_type_clss_sym)->m_parent;
            }
        }
        return false;
    }

    // The passed-object dummy argument of a sealed type's binding must be
    // declared with type(...): a class(...) one would defeat devirtualization.
    void ensure_sealed_pass_obj_dum_arg_is_not_class(ASR::Variable_t* arg,
            ASR::Function_t* func, ASR::symbol_t* clss_sym, Location &loc) {
        ASR::Struct_t* clss = ASR::down_cast<ASR::Struct_t>(clss_sym);
        if (!clss->m_is_sealed ||
                !ASRUtils::is_class_type(ASRUtils::type_get_past_pointer(arg->m_type))) {
            return;
        }
        std::string type_name = ASRUtils::symbol_name(clss_sym);
        if (clss->m_generic && clss->m_generic->type == ASR::struct_genericType::GenericTypeDefinition) {
            auto *definition = ASR::down_cast<ASR::GenericTypeDefinition_t>(clss->m_generic);
            type_name += "{";
            for (size_t i = 0; i < definition->n_parameters; i++) {
                if (i > 0) type_name += ",";
                type_name += ASRUtils::symbol_name(definition->m_parameters[i]);
            }
            type_name += "}";
        }
        diag.add(diag::Diagnostic(
            "the passed-object dummy argument '" + std::string(arg->m_name) +
            "' of the type-bound procedure '" + std::string(func->m_name) +
            "' of the sealed type '" + type_name + "' must be declared with type(" +
            type_name + "), not class(" + type_name + ")",
            diag::Level::Error, diag::Stage::Semantic, {
                diag::Label("", {arg->base.base.loc})}));
        throw SemanticAbort();
    }

    void ensure_matching_types_for_pass_obj_dum_arg(ASR::Function_t* func, char* pass_arg_name, ASR::symbol_t* clss_sym, Location &loc) {
        if (pass_arg_name == nullptr) {
            ASR::FunctionType_t* func_type = ASRUtils::get_FunctionType(*func);
            if (func_type->n_arg_types == 0 ||
                !arg_type_equal_to_class(func->m_args[0], clss_sym)) {
                diag.add(diag::Diagnostic(
                    "Passed object dummy argument does not match function argument",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {loc})}));
                throw SemanticAbort();
            }
            ASR::Variable_t* first_arg = ASRUtils::EXPR2VAR(func->m_args[0]);
            ensure_sealed_pass_obj_dum_arg_is_not_class(first_arg, func, clss_sym, loc);
            // Check for INTENT(IN) POINTER - issue warning but allow compilation
            if (ASRUtils::is_pointer(first_arg->m_type) &&
                first_arg->m_intent == ASR::intentType::In) {
                diag.add(diag::Diagnostic(
                    "Passed-object dummy argument '" + std::string(first_arg->m_name) +
                    "' of type-bound procedure '" + std::string(func->m_name) +
                    "' has the POINTER attribute, which is a non-standard extension.",
                    diag::Level::Warning, diag::Stage::Semantic, {
                        diag::Label("", {loc})}));
            }
        } else {
            bool is_pass_arg_name_found = false;
            for (size_t i = 0; i < func->n_args && !is_pass_arg_name_found; i++) {
                ASR::Variable_t* v = ASRUtils::EXPR2VAR(func->m_args[i]);
                if (strcmp(v->m_name, pass_arg_name) == 0) {
                    if (!arg_type_equal_to_class(ASRUtils::EXPR(
                            ASR::make_Var_t(al, v->base.base.loc, &v->base)), clss_sym)) {
                        diag.add(diag::Diagnostic(
                            "Passed object dummy argument " + std::string(pass_arg_name)
                            + " type does not match function argument",
                            diag::Level::Error, diag::Stage::Semantic, {
                                diag::Label("", {loc})}));
                        throw SemanticAbort();
                    }
                    ensure_sealed_pass_obj_dum_arg_is_not_class(v, func, clss_sym, loc);
                    // Check for INTENT(IN) POINTER - issue warning but allow compilation
                    if (ASRUtils::is_pointer(v->m_type) &&
                        v->m_intent == ASR::intentType::In) {
                        diag.add(diag::Diagnostic(
                            "Passed-object dummy argument '" + std::string(v->m_name) +
                            "' of type-bound procedure '" + std::string(func->m_name) +
                            "' has the POINTER attribute, which is a non-standard extension.",
                            diag::Level::Warning, diag::Stage::Semantic, {
                                diag::Label("", {loc})}));
                    }
                    is_pass_arg_name_found = true;
                }
            }
            if (!is_pass_arg_name_found) {
                diag.add(diag::Diagnostic(
                    "Passed object dummy argument " + std::string(pass_arg_name)
                    + " not found in function arguments",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {loc})}));
                throw SemanticAbort();
            }
        }
    }

    // The key of the derived type `dt_name` in class_deferred_procedures.
    // visit_DerivedTypeProc qualifies it with the module being visited, which
    // is also the module of a type declared in one of its procedures.
    static std::string class_deferred_procedures_key(const std::string &dt_name,
            ASR::Struct_t *clss) {
        ASR::Module_t *mod = ASRUtils::get_sym_module0(&clss->base);
        if (mod) {
            return std::string(mod->m_name) + "_" + dt_name;
        }
        return dt_name;
    }

    bool check_is_deferred(const std::string& pname, ASR::Struct_t* clss) {
        auto& cdf = class_deferred_procedures;
        std::string proc = class_deferred_procedures_key(clss->m_name, clss);
        if(cdf.count(proc) && cdf[proc].count(pname) && cdf[proc][pname].count("deferred")) {
            return true;
        }
        return false;
    }

    class PlaceholderVarReplacer : public ASR::BaseExprReplacer<PlaceholderVarReplacer> {
    public:
        const std::map<ASR::symbol_t*, ASR::symbol_t*> &placeholder_to_real;

        PlaceholderVarReplacer(
                const std::map<ASR::symbol_t*, ASR::symbol_t*> &placeholder_to_real_)
            : placeholder_to_real(placeholder_to_real_) {}

        void replace_Var(ASR::Var_t *x) {
            auto it = placeholder_to_real.find(x->m_v);
            if (it != placeholder_to_real.end()) {
                x->m_v = it->second;
            }
        }

        // An array constant of derived type holds its elements as
        // expressions, such as structure constants that give a procedure
        // pointer component a placeholder.
        void replace_ArrayConstant(ASR::ArrayConstant_t *x) {
            ASR::ttype_t* element_type = ASRUtils::type_get_past_array(
                ASRUtils::type_get_past_allocatable(x->m_type));
            if (!ASR::is_a<ASR::StructType_t>(*element_type)) {
                return;
            }
            ASR::expr_t** elements = static_cast<ASR::expr_t**>(x->m_data);
            size_t n = (size_t) ASRUtils::get_fixed_size_of_array(x->m_type);
            ASR::expr_t** current_expr_copy = current_expr;
            for (size_t i = 0; i < n; i++) {
                current_expr = &elements[i];
                replace_expr(elements[i]);
            }
            current_expr = current_expr_copy;
        }
    };

    // The procedure pointers, dummy procedures and procedures of the scopes
    // in which placeholders are replaced, see
    // `complete_procedure_interfaces()`.
    struct ProcedureInterfaceCompletion {
        const std::map<ASR::symbol_t*, ASR::symbol_t*> &placeholder_to_real;
        // In the order of the walk of the scopes.
        std::vector<ASR::Variable_t*> declarations;
        std::vector<ASR::Function_t*> procedures;
        // The declarations whose interface, and the procedures whose
        // signature, includes the interface of a replaced placeholder,
        // directly or through the interface of a dummy procedure or result.
        std::set<ASR::Variable_t*> stale_declarations;
        std::set<ASR::Function_t*> stale_procedures;
        std::set<ASR::Variable_t*> completed_declarations;
        std::set<ASR::Function_t*> completed_procedures;
        // The procedures whose signature is being completed, and the
        // declarations whose interface is, innermost last.
        std::set<ASR::Function_t*> procedures_in_progress;
        std::vector<ASR::Variable_t*> declarations_in_progress;
        // Whether a declaration has an interface that depends on its own
        // characteristics, which is reported.
        bool cyclic_interface = false;

        ProcedureInterfaceCompletion(
                const std::map<ASR::symbol_t*, ASR::symbol_t*> &placeholder_to_real_)
            : placeholder_to_real(placeholder_to_real_) {}

        // The procedure whose interface `var` is declared with, if it is a
        // procedure pointer or dummy procedure.
        ASR::Function_t *interface_of(ASR::Variable_t *var) const {
            ASR::symbol_t *iface = var->m_type_declaration;
            if (iface == nullptr || !ASR::is_a<ASR::FunctionType_t>(
                    *ASRUtils::type_get_past_pointer(var->m_type))) {
                return nullptr;
            }
            auto it = placeholder_to_real.find(iface);
            if (it != placeholder_to_real.end()) iface = it->second;
            iface = ASRUtils::symbol_get_past_external(iface);
            return iface && ASR::is_a<ASR::Function_t>(*iface)
                ? ASR::down_cast<ASR::Function_t>(iface) : nullptr;
        }

        // The dummy arguments and result of `func` that its signature has
        // the types of, with their positions; the result has position
        // `func->n_args`.
        static std::vector<std::pair<size_t, ASR::Variable_t*>>
                signature_variables(ASR::Function_t *func) {
            std::vector<std::pair<size_t, ASR::Variable_t*>> vars;
            for (size_t i = 0; i < func->n_args; i++) {
                if (ASR::Variable_t *arg = ASRUtils::expr_to_variable_or_null(
                        func->m_args[i])) {
                    vars.push_back({i, arg});
                }
            }
            if (func->m_return_var) {
                if (ASR::Variable_t *result = ASRUtils::expr_to_variable_or_null(
                        func->m_return_var)) {
                    vars.push_back({func->n_args, result});
                }
            }
            return vars;
        }

        void find_stale() {
            for (ASR::Variable_t *var : declarations) {
                if (placeholder_to_real.count(var->m_type_declaration) > 0) {
                    stale_declarations.insert(var);
                }
            }
            bool changed = true;
            while (changed) {
                changed = false;
                for (ASR::Function_t *func : procedures) {
                    if (stale_procedures.count(func) > 0) continue;
                    for (auto &item : signature_variables(func)) {
                        if (stale_declarations.count(item.second) > 0) {
                            stale_procedures.insert(func);
                            changed = true;
                            break;
                        }
                    }
                }
                for (ASR::Variable_t *var : declarations) {
                    if (stale_declarations.count(var) == 0
                            && stale_procedures.count(interface_of(var)) > 0) {
                        stale_declarations.insert(var);
                        changed = true;
                    }
                }
            }
        }
    };

    // Describes `name`, a dummy procedure or the procedure pointer result
    // of a procedure, in a diagnostic.
    static std::string signature_entity(const std::string &name,
            bool is_result) {
        return (is_result ? "procedure pointer result '"
            : "dummy procedure '") + name + "'";
    }

    // Describes `var`, a dummy procedure or procedure pointer result.
    static std::string signature_entity(ASR::Variable_t *var) {
        ASR::Function_t *owner = ASR::down_cast<ASR::Function_t>(
            ASR::down_cast<ASR::symbol_t>(var->m_parent_symtab->asr_owner));
        return signature_entity(var->m_name, owner->m_return_var != nullptr
            && ASRUtils::expr_to_variable_or_null(owner->m_return_var) == var);
    }

    // Reports the dummy procedures and procedure pointer result of the
    // procedure `proc_name` that `decl`, a procedure declaration statement
    // naming the procedure as their interface, declares: the interface
    // depends on their own characteristics (Fortran 2023 15.4.3.6).
    void check_self_dependent_interface(const AST::Declaration_t &decl,
            const std::string &proc_name) {
        bool reported = false;
        for (size_t i = 0; i < decl.n_syms; i++) {
            if (decl.m_syms[i].m_name == nullptr) continue;
            std::string name = to_lower(decl.m_syms[i].m_name);
            bool is_result = name == current_procedure_result;
            if (!is_result && std::find(current_procedure_args.begin(),
                    current_procedure_args.end(), name)
                    == current_procedure_args.end()) {
                continue;
            }
            std::string entity = signature_entity(name, is_result);
            report_self_dependent_interface(proc_name, entity, name,
                "'" + proc_name + "' has " + entity, decl.m_syms[i].loc);
            reported = true;
        }
        if (reported) {
            throw SemanticAbort();
        }
    }

    // Reports that the interface `iface` of `entity`, a dummy procedure or
    // procedure pointer result named `name`, depends on the characteristics
    // of `name` (Fortran 2023 15.4.3.6), as `cycle` tells.
    void report_self_dependent_interface(const std::string &iface,
            const std::string &entity, const std::string &name,
            const std::string &cycle, const Location &loc) {
        diag.add(diag::Diagnostic("interface '" + iface + "' of " + entity
            + " depends on the characteristics of '" + name + "'",
            diag::Level::Error, diag::Stage::Semantic,
            {diag::Label(cycle, {loc})}));
    }

    // Reports `var`, a dummy procedure or procedure pointer result whose
    // interface `iface` is reached again while the signature of `iface` is
    // being completed: through the declarations in progress since then,
    // which `var` ends, the interface depends on the characteristics of
    // `var`.
    void report_cyclic_interface(ASR::Variable_t *var, ASR::Function_t *iface,
            ProcedureInterfaceCompletion &c) {
        std::string cycle;
        for (ASR::Variable_t *decl : c.declarations_in_progress) {
            if (cycle.empty()
                    && decl->m_parent_symtab->asr_owner != &iface->base.base) {
                continue;
            }
            cycle += (cycle.empty() ? "'" + std::string(iface->m_name)
                + "' has " : ", which has ") + signature_entity(decl)
                + " with interface '" + std::string(
                    c.interface_of(decl)->m_name) + "'";
        }
        cycle += (cycle.empty() ? "'" + std::string(iface->m_name)
            + "' has " : ", which has ") + signature_entity(var);
        report_self_dependent_interface(iface->m_name, signature_entity(var),
            var->m_name, cycle, var->base.base.loc);
        c.cyclic_interface = true;
    }

    // Returns whether `type` refers to other entities, such as dummies of
    // the procedure declaring an entity of that type.
    bool type_has_dependencies(ASR::ttype_t *type) {
        SetChar dependencies;
        dependencies.reserve(al, 1);
        ASRUtils::collect_variable_dependencies(al, dependencies, type);
        return dependencies.size() > 0;
    }

    // Declares in `scope` the result of `iface`, a procedure whose interface
    // depends on its own characteristics, and returns it, or returns null
    // if `iface` is a subroutine or its result cannot be declared without
    // `iface`. A procedure pointer result, whose interface can lead back to
    // `iface`, points to an interface without dummy arguments or result. A
    // result whose array bounds or character length depend on other
    // entities, such as dummies of `iface`, is declared allocatable, with
    // deferred bounds and length, and a result whose other type parameters
    // do is not declared.
    ASR::expr_t *declare_result_of_cyclic_interface(ASR::Function_t *iface,
            SymbolTable *scope) {
        ASR::Variable_t *result = ASRUtils::expr_to_variable_or_null(
            iface->m_return_var);
        if (result == nullptr) {
            return nullptr;
        }
        const Location &loc = result->base.base.loc;
        ASR::ttype_t *type;
        ASR::symbol_t *type_declaration;
        if (ASR::is_a<ASR::FunctionType_t>(
                *ASRUtils::extract_type(result->m_type))) {
            if (!ASR::is_a<ASR::Pointer_t>(*result->m_type)) {
                return nullptr;
            }
            type_declaration = declare_unknown_interface(iface, scope, false);
            type = ASRUtils::TYPE(ASR::make_Pointer_t(al, loc,
                ASR::down_cast<ASR::Function_t>(
                    type_declaration)->m_function_signature));
        } else {
            type = ASRUtils::ExprStmtDuplicator(al).duplicate_ttype(
                result->m_type);
            if (type_has_dependencies(type)) {
                ASR::ttype_t *element = ASRUtils::type_get_past_array(type);
                if (ASR::is_a<ASR::String_t>(*element)
                        && type_has_dependencies(element)) {
                    ASR::String_t *str = ASR::down_cast<ASR::String_t>(
                        element);
                    element = ASRUtils::TYPE(ASR::make_String_t(al, loc,
                        str->m_kind, nullptr,
                        ASR::string_length_kindType::DeferredLength,
                        str->m_physical_type));
                    if (ASR::is_a<ASR::Array_t>(*type)) {
                        ASR::down_cast<ASR::Array_t>(type)->m_type = element;
                    } else {
                        type = element;
                    }
                }
                if (type_has_dependencies(ASRUtils::type_get_past_array(
                        type))) {
                    return nullptr;
                }
                type = ASRUtils::TYPE(ASRUtils::make_Allocatable_t_util(al,
                    loc, type));
            }
            type_declaration = ASRUtils::import_type_declaration(al,
                result->m_type_declaration, scope);
            if (type_declaration != nullptr
                    && !ASRUtils::is_named_from(type_declaration, scope)) {
                return nullptr;
            }
        }
        ASR::symbol_t *declared = ASR::down_cast<ASR::symbol_t>(
            ASRUtils::make_Variable_t_util(al, loc, scope, result->m_name,
                nullptr, 0, ASR::intentType::ReturnVar, nullptr, nullptr,
                result->m_storage, type, type_declaration, result->m_abi,
                result->m_access, result->m_presence, result->m_value_attr));
        scope->add_symbol(result->m_name, declared);
        return ASRUtils::EXPR(ASR::make_Var_t(al, loc, declared));
    }

    // Declares in `scope` an interface without dummy arguments standing for
    // `iface`, a procedure whose interface depends on its own
    // characteristics, and returns it. With `keep_result`, it keeps the
    // result of `iface` where possible, see
    // `declare_result_of_cyclic_interface()`.
    ASR::symbol_t *declare_unknown_interface(ASR::Function_t *iface,
            SymbolTable *scope, bool keep_result) {
        SymbolTable *iface_scope = al.make_new<SymbolTable>(scope);
        std::string name = scope->get_unique_name(
            generated_symbol_name(iface->m_name, "unknown_interface"), false);
        ASR::symbol_t *decl = ASR::down_cast<ASR::symbol_t>(
            ASRUtils::make_Function_t_util(al, iface->base.base.loc,
                iface_scope, s2c(al, name), nullptr, 0, nullptr, 0, nullptr, 0,
                keep_result
                    ? declare_result_of_cyclic_interface(iface, iface_scope)
                    : nullptr,
                ASR::abiType::Source, ASR::accessType::Private,
                ASR::deftypeType::Interface, nullptr, false, false, false,
                false, false, nullptr, 0, false, false, false));
        scope->add_symbol(name, decl);
        return decl;
    }

    // Makes `var`, a dummy procedure or procedure pointer result reported
    // for an interface `iface` that depends on its own characteristics,
    // declare its type with an interface without dummy arguments, as a
    // procedure declared with an undefined interface does, and returns its
    // type. Its type then names no procedure leading back to `var`, so it
    // agrees with the procedure naming it wherever they are compared. The
    // interface keeps the result of `iface` where possible, so that `var`
    // is still referenced as a function.
    ASR::ttype_t *declare_unknown_interface(ASR::Variable_t *var,
            ASR::Function_t *iface) {
        var->m_type_declaration = declare_unknown_interface(iface,
            var->m_parent_symtab, true);
        return ASR::down_cast<ASR::Function_t>(
            var->m_type_declaration)->m_function_signature;
    }

    // Makes `var`, a procedure pointer or dummy procedure whose interface
    // includes that of a replaced placeholder, take the completed
    // interface of the procedure it is declared with, imported into the
    // scope of `var` as a declaration naming the procedure imports it. That
    // interface is completed first, so that a copy made by the import does
    // not keep the placeholder interface of one of its dummy procedures.
    void complete_procedure_declaration(ASR::Variable_t *var,
            ProcedureInterfaceCompletion &c) {
        if (c.stale_declarations.count(var) == 0
                || !c.completed_declarations.insert(var).second) {
            return;
        }
        ASR::Function_t *iface = c.interface_of(var);
        auto it = c.placeholder_to_real.find(var->m_type_declaration);
        if (it != c.placeholder_to_real.end()) {
            var->m_type_declaration = ASRUtils::import_type_declaration(al,
                it->second, var->m_parent_symtab);
        }
        ASR::ttype_t *real_func_type;
        if (c.procedures_in_progress.count(iface) > 0) {
            report_cyclic_interface(var, iface, c);
            real_func_type = declare_unknown_interface(var, iface);
        } else {
            c.declarations_in_progress.push_back(var);
            complete_procedure_signature(iface, c);
            c.declarations_in_progress.pop_back();
            real_func_type = ASRUtils::import_procedure_type(al,
                iface->m_function_signature, var->m_parent_symtab);
        }
        if (ASR::is_a<ASR::Pointer_t>(*var->m_type)) {
            var->m_type = ASRUtils::TYPE(
                ASR::make_Pointer_t(al, var->base.base.loc, real_func_type));
        } else {
            var->m_type = real_func_type;
        }
        // A `null()` initializer has the type of the pointer it initializes.
        for (ASR::expr_t *init : {var->m_symbolic_value, var->m_value}) {
            if (init && ASR::is_a<ASR::PointerNullConstant_t>(*init)) {
                ASR::down_cast<ASR::PointerNullConstant_t>(init)->m_type
                    = var->m_type;
            }
        }
    }

    // Makes the signature of `func` take the completed types of its dummy
    // procedures and result whose interface includes that of a replaced
    // placeholder. A declaration whose interface is reached again through
    // a cycle of interfaces is reported, see
    // `complete_procedure_declaration()`.
    void complete_procedure_signature(ASR::Function_t *func,
            ProcedureInterfaceCompletion &c) {
        if (c.stale_procedures.count(func) == 0
                || !c.completed_procedures.insert(func).second) {
            return;
        }
        c.procedures_in_progress.insert(func);
        ASR::FunctionType_t *func_ft = ASR::down_cast<ASR::FunctionType_t>(
            func->m_function_signature);
        for (auto &[i, var] : c.signature_variables(func)) {
            if (c.stale_declarations.count(var) == 0) continue;
            complete_procedure_declaration(var, c);
            if (i < func->n_args) {
                if (i < func_ft->n_arg_types) {
                    func_ft->m_arg_types[i] = var->m_type;
                }
            } else {
                func_ft->m_return_var_type = var->m_type;
            }
        }
        c.procedures_in_progress.erase(func);
    }

    // Makes everything in `scope` and in every scope nested in it, such as
    // a derived type, procedure, BLOCK or template, refer to the procedures
    // that replace the placeholders of `replacer` instead. A procedure
    // pointer `null()` in an initializer, such as a constructor argument or
    // a component default filled into a constructor, refers to the
    // interface of its component, and so to the procedure instead. Collects
    // the procedure pointers, dummy procedures and procedures of the scopes
    // in `c`, whose interfaces are completed once all scopes are walked.
    void replace_placeholder_references(SymbolTable *scope,
            PlaceholderVarReplacer &replacer, ProcedureInterfaceCompletion &c) {
        if (scope->asr_owner != nullptr
                && ASR::is_a<ASR::symbol_t>(*scope->asr_owner)
                && ASR::is_a<ASR::Function_t>(
                    *ASR::down_cast<ASR::symbol_t>(scope->asr_owner))) {
            c.procedures.push_back(ASR::down_cast<ASR::Function_t>(
                ASR::down_cast<ASR::symbol_t>(scope->asr_owner)));
        }
        for (auto &[sym_name, sym] : scope->get_scope()) {
            if (replacer.placeholder_to_real.count(sym) > 0) continue;
            if (ASR::is_a<ASR::Variable_t>(*sym)) {
                ASR::Variable_t* var = ASR::down_cast<ASR::Variable_t>(sym);
                replacer.current_expr = &var->m_symbolic_value;
                replacer.replace_expr(var->m_symbolic_value);
                replacer.current_expr = &var->m_value;
                replacer.replace_expr(var->m_value);
                if (c.interface_of(var) != nullptr) {
                    c.declarations.push_back(var);
                }
            } else if (SymbolTable *nested = ASRUtils::symbol_symtab(sym)) {
                replace_placeholder_references(nested, replacer, c);
            }
        }
    }

    // Completes the interfaces of the procedure pointers, dummy procedures
    // and procedures collected in `c`: a procedure pointer or dummy
    // procedure declared with the interface of a placeholder takes that of
    // the procedure replacing it, as does the signature of a procedure with
    // such a dummy or result. So does each declaration, and each signature,
    // that includes such an interface through that of another procedure.
    // Each procedure's signature is completed before it is imported, so the
    // result does not depend on the order of the scopes.
    void complete_procedure_interfaces(ProcedureInterfaceCompletion &c) {
        c.find_stale();
        for (ASR::Function_t *func : c.procedures) {
            complete_procedure_signature(func, c);
        }
        for (ASR::Variable_t *var : c.declarations) {
            complete_procedure_declaration(var, c);
        }
    }

    // The scope that holds the procedure placeholder `placeholder`, and so
    // every declaration that has referenced it: the scope that looks the
    // procedure up, or its host.
    static SymbolTable *proc_placeholder_scope(ASR::symbol_t *placeholder) {
        return ASR::down_cast<ASR::Function_t>(placeholder)->m_symtab->parent;
    }

    // The procedure that the placeholder `pending` stands for, if it is
    // defined yet: its name as seen from the scope looking it up, where
    // placeholders hide it until they are replaced.
    ASR::symbol_t *proc_placeholder_target(const ProcPlaceholder &pending) {
        for (SymbolTable *s = pending.scope; s; s = s->parent) {
            ASR::symbol_t *sym = s->get_symbol(pending.name);
            if (sym && !is_pending_proc_placeholder(sym)) {
                if ((is_fortran_intrinsic_function(pending.name)
                        || is_intrinsic_registry_subroutine(pending.name))
                        && is_undeclared_same_file_external(sym, pending.name,
                            pending.scope)) {
                    continue;
                }
                return sym;
            }
        }
        return nullptr;
    }

    void resolve_proc_pointer_placeholders() {
        // After all interfaces/functions have been processed, update
        // m_type_declaration and m_type for procedure pointer variables
        // inside structs and function parameters that still reference
        // a placeholder Function_t. A placeholder is replaced by the
        // procedure that the scope looking it up has once it, or a host of
        // it, defines the procedure; until then it stays pending.
        std::map<ASR::symbol_t*, ASR::symbol_t*> placeholder_to_real;
        std::vector<ProcPlaceholder> unresolved_placeholders;
        // The scopes holding the references to the replaced placeholders,
        // in the order of `pending_proc_placeholders`.
        std::vector<SymbolTable*> scopes;
        for (auto &pending : pending_proc_placeholders) {
            ASR::symbol_t *real_sym = proc_placeholder_target(pending);
            // A procedure declaration statement whose interface is declared
            // later is visited after the declarations that follow it. When
            // one of them names the procedure it declares, the placeholder
            // stands for the interface that the procedure was declared with.
            if (real_sym != nullptr && ASR::is_a<ASR::Variable_t>(
                    *ASRUtils::symbol_get_past_external(real_sym))) {
                ASR::symbol_t *iface = ASR::down_cast<ASR::Variable_t>(
                    ASRUtils::symbol_get_past_external(real_sym))
                        ->m_type_declaration;
                real_sym = iface && !is_pending_proc_placeholder(iface)
                    ? iface : nullptr;
            }
            if (real_sym == nullptr || !ASR::is_a<ASR::Function_t>(
                    *ASRUtils::symbol_get_past_external(real_sym))) {
                unresolved_placeholders.push_back(pending);
                continue;
            }
            placeholder_to_real[pending.placeholder] = real_sym;
            // The global scope holds only program units, so only the
            // scope looking the procedure up refers to a placeholder there.
            SymbolTable *scope = proc_placeholder_scope(pending.placeholder);
            scope = scope->parent ? scope : pending.scope;
            if (std::find(scopes.begin(), scopes.end(), scope) == scopes.end()) {
                scopes.push_back(scope);
            }
        }
        // A replaced placeholder no longer hides the procedure, also from
        // the declarations importing the procedure's interface below.
        for (auto &pending : pending_proc_placeholders) {
            if (placeholder_to_real.count(pending.placeholder) == 0) continue;
            SymbolTable *scope = proc_placeholder_scope(pending.placeholder);
            std::string key = ASRUtils::symbol_name(pending.placeholder);
            if (scope->get_symbol(key) == pending.placeholder) {
                scope->erase_symbol(key);
            }
        }
        if (!placeholder_to_real.empty()) {
            PlaceholderVarReplacer replacer(placeholder_to_real);
            ProcedureInterfaceCompletion completion(placeholder_to_real);
            for (SymbolTable *scope : scopes) {
                bool nested = false;
                for (SymbolTable *s = scope->parent; s && !nested; s = s->parent) {
                    nested = std::find(scopes.begin(), scopes.end(), s)
                        != scopes.end();
                }
                if (!nested) {
                    replace_placeholder_references(scope, replacer, completion);
                }
            }
            complete_procedure_interfaces(completion);
            if (completion.cyclic_interface
                    && !compiler_options.continue_compilation) {
                throw SemanticAbort();
            }
        }
        pending_proc_placeholders = std::move(unresolved_placeholders);
        // A procedure given to a procedure pointer component before the
        // procedure or the component's interface is defined is checked
        // against the component as the structure constructor checks one
        // whose interface and procedure are both known. One that still waits
        // for either is checked once its host is complete, see
        // `DeferredProcedureComponentValueScope`; a placeholder that no
        // procedure replaces is reported then. Every mismatch is reported
        // before compilation stops.
        bool deferred_value_mismatch = false;
        std::vector<DeferredProcedureComponentValue> unresolved_values;
        for (auto &value : deferred_procedure_component_values) {
            auto it = placeholder_to_real.find(value.procedure);
            if (it != placeholder_to_real.end()) {
                value.procedure = it->second;
            }
            ASR::symbol_t* iface = value.member->m_type_declaration;
            if (is_pending_proc_placeholder(value.procedure)
                    || (iface != nullptr && is_pending_proc_placeholder(iface))) {
                unresolved_values.push_back(value);
                continue;
            }
            ASR::expr_t* target = ASRUtils::EXPR(
                ASR::make_Var_t(al, value.loc, value.procedure));
            if (!procedure_component_value_matches(value.member, target)) {
                deferred_value_mismatch = true;
            }
        }
        deferred_procedure_component_values = std::move(unresolved_values);
        if (deferred_value_mismatch && !compiler_options.continue_compilation) {
            throw SemanticAbort();
        }
    }

    void resolve_pending_proc_ptr_inits() {
        // The target and the interface of each pointer are known now, unless
        // one is still a placeholder that no procedure defines, which is
        // reported afterwards instead. A target that is not a procedure or a
        // variable, or a known target that does not match a known interface,
        // is reported, every mismatch before compilation stops.
        bool init_mismatch = false;
        for (auto &item : pending_proc_ptr_inits) {
            ASR::symbol_t *proc_sym = item.resolve_scope->resolve_symbol(item.proc_name);
            if (!proc_sym) {
                diag.semantic_error_label("Variable '" + item.proc_name
                    + "' is not declared", {item.loc},
                    "'" + item.proc_name + "' is undeclared");
                throw SemanticAbort();
            }
            ASR::symbol_t *proc_past = ASRUtils::symbol_get_past_external(proc_sym);
            if (!ASR::is_a<ASR::Function_t>(*proc_past)
                    && !ASR::is_a<ASR::Variable_t>(*proc_past)) {
                report_not_variable_or_procedure(item.proc_name, item.loc,
                    proc_past);
                init_mismatch = true;
                continue;
            }
            ASR::expr_t *init_expr = ASRUtils::EXPR(
                ASR::make_Var_t(al, item.loc, proc_sym));
            ASR::symbol_t *iface = item.var->m_type_declaration;
            if (!is_pending_proc_placeholder(proc_sym)
                    && !(iface && is_pending_proc_placeholder(iface))) {
                SymbolTable *saved_scope = current_scope;
                current_scope = item.var->m_parent_symtab;
                bool ok = check_and_cast_proc_ptr_initializer(item.var->m_type,
                    iface, init_expr, ASRUtils::expr_type(init_expr));
                current_scope = saved_scope;
                if (!ok) {
                    init_mismatch = true;
                    continue;
                }
            }
            item.var->m_symbolic_value = init_expr;
            item.var->m_value = nullptr;
            SetChar variable_dependencies_vec;
            variable_dependencies_vec.reserve(al, 1);
            ASRUtils::collect_variable_dependencies(al, variable_dependencies_vec,
                item.var->m_type, item.var->m_symbolic_value, item.var->m_value,
                item.var->m_name);
            item.var->m_dependencies = variable_dependencies_vec.p;
            item.var->n_dependencies = variable_dependencies_vec.n;
        }
        pending_proc_ptr_inits.clear();
        if (init_mismatch && !compiler_options.continue_compilation) {
            throw SemanticAbort();
        }
    }

    // A type declared in a module procedure can bind a module procedure
    // defined after that procedure. Such a binding is added once the
    // module's procedures are defined.
    struct LaterModuleProcedureBinding {
        SymbolTable *scope;
        std::string dt_name;
        std::string binding;
        std::map<std::string, ClassProcInfo> info;
        std::map<std::string, Location> attributes;
    };
    std::vector<LaterModuleProcedureBinding> later_module_procedure_bindings;
    // The generic bindings of the derived types declared in a procedure.
    // They are added once the program unit that contains the procedure is
    // complete, after all specific bindings, including those added once the
    // module's procedures are defined. A templated procedure is not a
    // program unit, so this also holds for it. An instantiation in a body
    // copies its body and local types after this visitor, so the copies are
    // complete. Two kinds of instantiation are made during this visitor and
    // copy the local types before the host has completed them: an
    // `instantiate` statement in a procedure of the same host, and an
    // instantiation in a specification expression (empty body, #13731).
    // Their copies can lack an inherited specific or a later module
    // procedure named by a generic. A template nested in a host is also an
    // exception; see add_procedure_generic_class_procedures().
    struct LaterGenericClassProcedures {
        SymbolTable *scope;
        // The number of scopes that enclose `scope`.
        size_t depth;
        std::map<std::string, std::map<std::string,
            std::vector<std::string>>> generic_class_procedures;
        std::map<std::string, std::map<std::string,
            ASR::accessType>> generic_class_procedure_access;
    };
    std::vector<LaterGenericClassProcedures> later_generic_class_procedures;

    // Sets aside the generic bindings of the derived types declared in the
    // procedure being completed.
    void set_aside_procedure_generic_class_procedures() {
        LaterGenericClassProcedures generics;
        generics.scope = current_scope;
        generics.depth = 0;
        for (SymbolTable *s = current_scope->parent; s; s = s->parent) {
            generics.depth++;
        }
        generics.generic_class_procedures.swap(generic_class_procedures);
        generics.generic_class_procedure_access.swap(
            generic_class_procedure_access);
        later_generic_class_procedures.push_back(std::move(generics));
    }

    // Adds the generic bindings set aside by the procedures nested in the
    // program unit being completed, the scope of the outer procedures before
    // the scope of the inner ones. A derived type can only extend a type of
    // its own scope, of an enclosing scope or of another module, so its
    // parent then has all its bindings when its generic bindings are added
    // and the parent's generic bindings are merged. The exception is a
    // template nested in a module or main program: it completes before its
    // host adds the specific bindings of the host's types and the bindings
    // that name later module procedures, so a generic of a type in the
    // template or in its procedures cannot name those yet.
    void add_procedure_generic_class_procedures() {
        SymbolTable *unit_scope = current_scope;
        std::vector<LaterGenericClassProcedures> generics, others;
        for (auto &later : later_generic_class_procedures) {
            SymbolTable *s = later.scope;
            while (s != nullptr && s != unit_scope) s = s->parent;
            if (s == unit_scope) {
                generics.push_back(std::move(later));
            } else {
                others.push_back(std::move(later));
            }
        }
        later_generic_class_procedures.swap(others);
        std::stable_sort(generics.begin(), generics.end(),
            [](const LaterGenericClassProcedures &a,
                    const LaterGenericClassProcedures &b) {
                return a.depth < b.depth;
            });
        GenericClassProcedureScope unit_generics(*this);
        for (auto &later : generics) {
            current_scope = later.scope;
            generic_class_procedures.swap(later.generic_class_procedures);
            generic_class_procedure_access.swap(
                later.generic_class_procedure_access);
            try {
                add_generic_class_procedures();
            } catch (SemanticAbort &) {
                generic_class_procedures.clear();
                generic_class_procedure_access.clear();
                if (!compiler_options.continue_compilation) {
                    current_scope = unit_scope;
                    throw;
                }
            }
        }
        current_scope = unit_scope;
    }

    void add_later_module_procedure_bindings() {
        std::vector<LaterModuleProcedureBinding> bindings;
        bindings.swap(later_module_procedure_bindings);
        SymbolTable *scope = current_scope;
        for (auto &later : bindings) {
            current_scope = later.scope;
            ASR::Struct_t *clss = ASR::down_cast<ASR::Struct_t>(
                ASRUtils::symbol_get_past_external(
                    current_scope->resolve_symbol(later.dt_name)));
            class_procedures[later.dt_name][later.binding] = later.info;
            if (!later.attributes.empty()) {
                class_deferred_procedures[class_deferred_procedures_key(
                    later.dt_name, clss)][later.binding] = later.attributes;
            }
            try {
                add_class_procedures();
                check_overrides_of_later_binding(clss, later.binding);
            } catch (SemanticAbort &) {
                class_procedures.clear();
                class_deferred_procedures.clear();
                if (!compiler_options.continue_compilation) {
                    current_scope = scope;
                    throw;
                }
            }
        }
        current_scope = scope;
    }

    // The bindings of an extension of `clss` were checked against the
    // bindings they override when they were added. A binding `name` of
    // `clss` added later did not exist then, so the bindings that override
    // it are checked now. An extension of a type declared in a procedure is
    // declared in the same procedure or in a scope nested in it.
    void check_overrides_of_later_binding(ASR::Struct_t *clss,
            const std::string &name) {
        ASR::symbol_t *late = clss->m_symtab->get_symbol(name);
        if (late == nullptr
                || !ASR::is_a<ASR::StructMethodDeclaration_t>(*late)) {
            return;
        }
        std::function<void(SymbolTable*)> check_scope = [&](SymbolTable *scope) {
            for (auto &item : scope->get_scope()) {
                ASR::symbol_t *sym = item.second;
                if (ASR::is_a<ASR::Struct_t>(*sym)) {
                    ASR::Struct_t *ext = ASR::down_cast<ASR::Struct_t>(sym);
                    ASR::symbol_t *b = ext->m_symtab->get_symbol(name);
                    if (ext != clss && b != nullptr
                            && ASR::is_a<ASR::StructMethodDeclaration_t>(*b)) {
                        ASR::StructMethodDeclaration_t *binding =
                            ASR::down_cast<ASR::StructMethodDeclaration_t>(b);
                        if (ASRUtils::overridden_binding(*binding)
                                == ASR::down_cast<ASR::StructMethodDeclaration_t>(late)) {
                            check_class_procedure_override(ext, binding,
                                binding->base.base.loc);
                        }
                    }
                } else if (ASR::is_a<ASR::Function_t>(*sym)) {
                    check_scope(ASR::down_cast<ASR::Function_t>(sym)->m_symtab);
                } else if (ASR::is_a<ASR::Block_t>(*sym)) {
                    check_scope(ASR::down_cast<ASR::Block_t>(sym)->m_symtab);
                }
            }
        };
        check_scope(clss->m_symtab->parent);
    }

    void add_class_procedures() {
        for (auto &proc : class_procedures) {
            ASR::symbol_t* clss_sym = ASRUtils::symbol_get_past_external(
                current_scope->resolve_symbol(proc.first));
            ASR::Struct_t *clss = ASR::down_cast<ASR::Struct_t>(clss_sym);
            SymbolTable* proc_scope = ASRUtils::symbol_parent_symtab(clss_sym);
            for (auto &pname : proc.second) {
                auto &loc = pname.second["procedure"].loc;
                auto& cdf = class_deferred_procedures;
                bool is_pass = pname.second.count("pass");
                bool is_deferred = check_is_deferred(pname.first, clss);
                std::string new_dt_name = class_deferred_procedures_key(
                    proc.first, clss);
                bool is_nopass = (cdf.count(new_dt_name) && cdf[new_dt_name].count(pname.first) && cdf[new_dt_name][pname.first].count("nopass"));
                if (is_pass && is_nopass) {
                    diag.add(diag::Diagnostic("Pass and NoPass attributes cannot be provided together",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("pass specified here", { pname.second["pass"].loc} ),
                            diag::Label("nopass specified here", { cdf[new_dt_name][pname.first]["nopass"] })
                        }));
                    throw SemanticAbort();
                }

                ASR::symbol_t *proc_sym = proc_scope->resolve_symbol(pname.second["procedure"].name);
                if (proc_sym == nullptr && !is_deferred
                        && procedure_declared_later(pname.second["procedure"].name)
                            == ProcedureDeclaredLater::InModule) {
                    LaterModuleProcedureBinding later;
                    later.scope = current_scope;
                    later.dt_name = proc.first;
                    later.binding = pname.first;
                    later.info = pname.second;
                    if (cdf.count(new_dt_name) && cdf[new_dt_name].count(pname.first)) {
                        later.attributes = cdf[new_dt_name][pname.first];
                    }
                    later_module_procedure_bindings.push_back(later);
                    continue;
                }
                // A binding names a module procedure or an external procedure
                // with an explicit interface, never an internal procedure.
                // The traits extension lets a type of a main program that
                // adopts traits, or that an implements statement names, bind
                // the program's internal procedures.
                bool trait_adopter = clss->n_trait_obligations > 0
                    || implements_statement_types.count({proc_scope, proc.first});
                if (proc_sym == nullptr || (!is_deferred && !trait_adopter
                        && is_internal_procedure_target(proc_sym,
                            pname.second["procedure"].name))) {
                    if (is_deferred) {
                        diag.add(diag::Diagnostic(
                            "Interface must be specified for DEFERRED binding",
                            diag::Level::Error, diag::Stage::Semantic, {
                                diag::Label("", {cdf[new_dt_name][pname.first]["deferred"]})}));
                        throw SemanticAbort();
                    } else {
                        diag.add(diag::Diagnostic(
                            "'" + pname.second["procedure"].name + "' must be a module procedure"
                            " or an external procedure with an explicit interface",
                            diag::Level::Error, diag::Stage::Semantic, {
                                diag::Label("", {loc})}));
                        throw SemanticAbort();
                    }
                }
                ASR::Function_t *func = ASRUtils::trait_method_function(proc_sym);
                if (!func) {
                    diag.add(diag::Diagnostic(
                        "a type-bound binding must name a procedure",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {loc})}));
                    if (compiler_options.continue_compilation) {
                        continue;
                    }
                    throw SemanticAbort();
                }
                // A generic binding's specific procedure is owned by its
                // Template; the type's scope names it through an import, which
                // also keeps the binding loadable from a module file.
                // Otherwise the binding names the procedure as resolved, so
                // a procedure of another module is named through its import.
                if (ASRUtils::trait_method_template(*func)) {
                    proc_sym = make_operator_proc_visible(&func->base, "trait", proc_scope);
                }
                // FIXME: pname.second["procedure"].name is set to the UseSymbol remote_sym if there is no interface.
                //        If the UseSymbol remote_sym is declared in an interface and defined in another submodule, this throws on valid code
                // if (!is_deferred &&
                //     ASRUtils::get_FunctionType(*func)->m_deftype == ASR::deftypeType::Interface) {
                //     diag.add(diag::Diagnostic(
                //         "PROCEDURE(interface) should be declared DEFERRED",
                //         diag::Level::Error, diag::Stage::Semantic, {
                //             diag::Label("", {loc})}));
                //     throw SemanticAbort();
                // }
                Str s;
                s.from_str_view(pname.first);
                char *name = s.c_str(al);
                s.from_str_view(pname.second["procedure"].name);
                char *proc_name = s.c_str(al);
                char* pass_arg_name = nullptr;
                if( is_pass && pname.second["pass"].name.length() > 0) {
                    pass_arg_name = s2c(al, pname.second["pass"].name);
                }
                if (!is_nopass) {
                    ensure_matching_types_for_pass_obj_dum_arg(func, pass_arg_name, clss_sym, loc);
                }
                ASR::accessType access = pname.second["procedure"].access;
                ASR::asr_t *v = ASR::make_StructMethodDeclaration_t(al, loc,
                    clss->m_symtab, name, pass_arg_name,
                    proc_name, proc_sym, ASR::abiType::Source,
                    is_deferred, is_nopass, access, nullptr);
                ASR::symbol_t *cls_proc_sym = ASR::down_cast<ASR::symbol_t>(v);
                clss->m_symtab->add_symbol(pname.first, cls_proc_sym);
                sync_pdt_specialization_symbols(clss, proc_scope);
            }
        }
        check_class_procedure_overrides();
        // An extension fills its ancestors' member slots, so they come first.
        std::vector<std::pair<size_t, ASR::Struct_t*>> types;
        for (auto &proc : class_procedures) {
            ASR::symbol_t *type = ASRUtils::symbol_get_past_external(
                current_scope->resolve_symbol(proc.first));
            if (!type || !ASR::is_a<ASR::Struct_t>(*type)) continue;
            size_t depth = 0;
            for (ASR::symbol_t *parent = ASR::down_cast<ASR::Struct_t>(type)->m_parent;
                    parent && depth < 1000; depth++) {
                parent = ASRUtils::symbol_get_past_external(parent);
                if (!ASR::is_a<ASR::Struct_t>(*parent)) break;
                parent = ASR::down_cast<ASR::Struct_t>(parent)->m_parent;
            }
            types.push_back({depth, ASR::down_cast<ASR::Struct_t>(type)});
        }
        std::stable_sort(types.begin(), types.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
        for (auto &type : types) create_member_slots(*type.second);
        class_procedures.clear();
        class_deferred_procedures.clear();
    }

    // The name of the derived type that declares the binding `x` overrides.
    std::string overridden_binding_owner(
            const ASR::StructMethodDeclaration_t &x) {
        ASR::StructMethodDeclaration_t *base = ASRUtils::overridden_binding(x);
        if (base == nullptr || base->m_parent_symtab == nullptr) return "";
        ASR::symbol_t *owner = ASR::down_cast<ASR::symbol_t>(
            base->m_parent_symtab->asr_owner);
        return std::string(ASRUtils::symbol_name(owner));
    }

    // Points a rejected override back at the binding it failed to override,
    // which is what the type would have had if the override were absent.
    void adopt_overridden_binding(ASR::StructMethodDeclaration_t *x) {
        ASR::StructMethodDeclaration_t *base = ASRUtils::overridden_binding(*x);
        if (base == nullptr) return;
        x->m_proc = base->m_proc;
        x->m_proc_name = base->m_proc_name;
        x->m_self_argument = base->m_self_argument;
        x->m_is_nopass = base->m_is_nopass;
        x->m_dispatch_proc = base->m_dispatch_proc;
    }

    // Fortran 2018 7.5.7.3: an overriding type-bound procedure must have the
    // same interface as the one it overrides, apart from the passed-object
    // dummy argument. A dispatch through the parent type is compiled against
    // the parent's interface, so a mismatch calls the overriding procedure
    // with arguments it was not declared to take. This runs once every binding
    // has been added, because a parent declared in the same scoping unit is
    // not necessarily processed before the type extending it.
    void check_class_procedure_overrides() {
        for (auto &proc : class_procedures) {
            ASR::symbol_t* clss_sym = ASRUtils::symbol_get_past_external(
                current_scope->resolve_symbol(proc.first));
            if (clss_sym == nullptr || !ASR::is_a<ASR::Struct_t>(*clss_sym)) {
                continue;
            }
            ASR::Struct_t *clss = ASR::down_cast<ASR::Struct_t>(clss_sym);
            for (auto &pname : proc.second) {
                ASR::symbol_t *sym = clss->m_symtab->get_symbol(pname.first);
                if (sym == nullptr ||
                        !ASR::is_a<ASR::StructMethodDeclaration_t>(*sym)) {
                    continue;
                }
                check_class_procedure_override(clss,
                    ASR::down_cast<ASR::StructMethodDeclaration_t>(sym),
                    pname.second["procedure"].loc);
            }
        }
    }

    void check_class_procedure_override(ASR::Struct_t *clss,
            ASR::StructMethodDeclaration_t *binding, const Location &loc) {
        ASR::symbol_t *proc_sym = ASRUtils::symbol_get_past_external(
            binding->m_proc);
        if (proc_sym == nullptr || !ASR::is_a<ASR::Function_t>(*proc_sym)) {
            return;
        }
        std::string what = "Type bound procedure '" +
            std::string(binding->m_name) + "' of '" +
            std::string(clss->m_name) + "' overriding the binding of "
            "the same name in '" + overridden_binding_owner(*binding) +
            "'";
        ASRUtils::InterfaceMismatch m =
            ASRUtils::binding_override_mismatch(*binding,
                ASR::down_cast<ASR::Function_t>(proc_sym), what, true);
        if (m.mismatch) {
            diag.add(diag::Diagnostic(m.message,
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {loc})}));
            if (!compiler_options.continue_compilation) {
                throw SemanticAbort();
            }
            // Continuing means the rest of the file still has to be
            // walked, and every later stage assumes a binding it can
            // dispatch through. Leaving this one in place hands them a
            // procedure the parent's interface does not describe, so
            // the type keeps the binding it inherited instead.
            adopt_overridden_binding(binding);
        } else {
            create_sealed_dispatch_adapter(*binding,
                *ASR::down_cast<ASR::Function_t>(proc_sym), *clss);
        }
    }

    void visit_Use(const AST::Use_t &x) {
        UsedModule used = used_module(x);
        std::string msym = used.name;
        SymbolTable *tu_symtab = current_scope->get_tu_scope();
        ASR::symbol_t *t = tu_symtab->resolve_symbol(msym);
        check_used_module(x, used, t);
        Str msym_c; msym_c.from_str_view(msym);
        char *msym_cc = msym_c.c_str(al);
        current_module_dependencies.push_back(al, msym_cc);

        bool load_submodules = (!compiler_options.separate_compilation && in_program);
        if (!t) {
            t = (ASR::symbol_t*)(ASRUtils::load_module(al, tu_symtab,
                msym, x.base.base.loc, used.intrinsic, loaded_submodules, compiler_options.po, !diag.has_error(),
                [&](const std::string &msg, const Location &loc) {
                    diag.add(diag::Diagnostic(
                        msg, diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {loc})}));
                    throw SemanticAbort();
            }, lm, compiler_options.separate_compilation, load_submodules));
        } else {
            if (!ASR::is_a<ASR::Module_t>(*t)) {
                diag.add(diag::Diagnostic(
                    "The symbol '" + msym + "' must be a module",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.base.base.loc})}));
                throw SemanticAbort();
            }
            ASR::Module_t* mod = ASR::down_cast<ASR::Module_t>(t);
            if (load_submodules) {
                ASRUtils::load_dependent_submodules(al, tu_symtab, mod, x.base.base.loc,
                                                    loaded_submodules, compiler_options.po, !diag.has_error(),
                                                    [&](const std::string &msg, const Location &loc) {
                                                        diag.add(diag::Diagnostic(
                                                            msg, diag::Level::Error, diag::Stage::Semantic, {
                                                                diag::Label("", {loc})}));
                                                        throw SemanticAbort();
                                                    }, lm);

                // Create a temporary TranslationUnit just for fixing the symbols
                ASR::asr_t *orig_asr_owner = tu_symtab->asr_owner;
                ASR::TranslationUnit_t *tu
                    = ASR::down_cast2<ASR::TranslationUnit_t>(ASR::make_TranslationUnit_t(al, x.base.base.loc,
                        tu_symtab, nullptr, 0, nullptr));

                // Fix all external symbols and update dependencies
                ASRUtils::fix_translation_unit(al, tu, tu_symtab, !diag.has_error());
                tu_symtab->asr_owner = orig_asr_owner;
            }
        }
        ASR::Module_t *m = ASR::down_cast<ASR::Module_t>(t);
        this->import_use_symbols(m, x);
    }

    void visit_GenericName(const AST::GenericName_t& x) {
        std::string generic_name = to_lower(std::string(x.m_name));
        ASR::accessType access = binding_dflt_access;
        for (size_t i = 0; i < x.n_attr; i++) {
            if (AST::is_a<AST::SimpleAttribute_t>(*x.m_attr[i])) {
                AST::simple_attributeType attr = AST::down_cast<
                    AST::SimpleAttribute_t>(x.m_attr[i])->m_attr;
                if (attr == AST::simple_attributeType::AttrPrivate) {
                    access = ASR::accessType::Private;
                } else if (attr == AST::simple_attributeType::AttrPublic) {
                    access = ASR::accessType::Public;
                }
            }
        }
        generic_class_procedure_access[dt_name][generic_name] = access;
        for( size_t i = 0; i < x.n_names; i++ ) {
            std::string x_m_name = std::string(x.m_names[i]);
            generic_class_procedures[dt_name][generic_name].push_back(to_lower(x_m_name));
        }
    }

    void visit_GenericAssignment(const AST::GenericAssignment_t& x) {
        std::string generic_name = "~assign";
        for( size_t i = 0; i < x.n_names; i++ ) {
            std::string x_m_name = std::string(x.m_names[i]);
            generic_class_procedures[dt_name][generic_name].push_back(to_lower(x_m_name));
        }
    }

    void visit_GenericOperator(const AST::GenericOperator_t &x) {
        std::string generic_name = intrinsic2str[x.m_op];
        for( size_t i = 0; i < x.n_names; i++ ) {
            std::string x_m_name = std::string(x.m_names[i]);
            generic_class_procedures[dt_name][generic_name].push_back(
                to_lower(x_m_name));
        }
    }

    void visit_GenericWrite(const AST::GenericWrite_t &x) {
        // this can only either be "~write_formatted" or "~write_unformatted"
        std::string generic_name = "~write_" + to_lower(std::string(x.m_id));
        for (size_t i = 0; i < x.n_names; i++) {
            std::string x_m_name = std::string(x.m_names[i]);
            generic_class_procedures[dt_name][generic_name].push_back(
                to_lower(x_m_name)
            );
        }
    }

    void visit_GenericRead(const AST::GenericRead_t &x) {
        std::string generic_name = "~read_" + to_lower(std::string(x.m_id));
        for (size_t i = 0; i < x.n_names; i++) {
            std::string x_m_name = std::string(x.m_names[i]);
            generic_class_procedures[dt_name][generic_name].push_back(
                to_lower(x_m_name)
            );
        }
    }

    void visit_GenericDefinedOperator(const AST::GenericDefinedOperator_t &x) {
        std::string generic_name = "~def_op~" + std::string(x.m_optype);
        for( size_t i = 0; i < x.n_names; i++ ) {
            std::string x_m_name = std::string(x.m_names[i]);
            generic_class_procedures[dt_name][generic_name].push_back(
                to_lower(x_m_name));
        }
    }

    // Declares one deferred procedure named `name`, whose interface is the
    // already declared procedure `iface_fn`. R1622 borrows an interface instead
    // of defining one, so the interface is duplicated into this scope under the
    // declared name and then given the flags that the spellings which define
    // the interface in place (a bare subprogram of a requirement, or an
    // interface body) give a deferred procedure: an Implementation, because the
    // deferred procedure is not itself an interface to some other procedure,
    // and deterministic and side effect free, because every instantiation
    // argument it can be bound to is.
    void declare_deferred_procedure(const std::string &name,
            ASR::Function_t *iface_fn, const Location &loc) {
        ASRUtils::SymbolDuplicator duplicator(al);
        ASR::symbol_t *proc = duplicator.duplicate_Function(iface_fn,
            current_scope);
        if (!proc) {
            diag.add(diag::Diagnostic(
                "the interface of the deferred procedure '" + name
                + "' is too complex to be copied",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {loc})}));
            throw SemanticAbort();
        }
        ASR::Function_t *proc_fn = ASR::down_cast<ASR::Function_t>(proc);
        proc_fn->base.base.loc = loc;
        proc_fn->m_name = s2c(al, name);
        proc_fn->m_access = dflt_access;
        proc_fn->m_deterministic = true;
        proc_fn->m_side_effect_free = true;
        ASR::FunctionType_t *proc_type = ASRUtils::get_FunctionType(proc_fn);
        proc_type->m_deftype = ASR::deftypeType::Implementation;
        proc_type->m_is_restriction = is_requirement;
        current_scope->add_symbol(name, proc);
    }

    // F2028 R1622 (J3/26-007r1, 16.4.1.4):
    //     deferred-proc-decl-stmt is DEFERRED PROCEDURE ( interface-name )
    //                                [ :: ] deferred-proc-name-list
    // Every name of the list is declared as a deferred procedure with the
    // interface that interface-name names, instead of one spelled out in place.
    void visit_DeferredProcedure(const AST::DeferredProcedure_t &x) {
        // A deferred procedure is a deferred argument, so the statement only
        // has a meaning in a scoping unit that has deferred arguments: a
        // requirement, a template or a templated procedure.
        if (!has_deferred_args) {
            diag.add(diag::Diagnostic(
                "a deferred procedure can only be declared in a requirement, "
                "a template or a templated procedure",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }
        std::string iface_name = to_lower(x.m_interface_name);
        ASR::symbol_t *iface_sym = current_scope->resolve_symbol(iface_name);
        if (!iface_sym) {
            diag.add(diag::Diagnostic(
                "the interface '" + iface_name + "' is not declared",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }
        ASR::symbol_t *iface = ASRUtils::symbol_get_past_external(iface_sym);
        if (!iface || !ASR::is_a<ASR::Function_t>(*iface)) {
            // A name that is not a procedure with an explicit interface, or
            // that is a generic name, cannot serve as an interface-name.
            diag.add(diag::Diagnostic(
                "'" + iface_name + "' is not an interface",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc}),
                    diag::Label("declared here", {iface_sym->base.loc}, false)
                }));
            throw SemanticAbort();
        }
        ASR::Function_t *iface_fn = ASR::down_cast<ASR::Function_t>(iface);
        for (size_t i=0; i<x.n_names; i++) {
            std::string name = to_lower(x.m_names[i].m_arg);
            // C1622: a deferred-proc-name shall be the name of a deferred
            // procedure, that is a deferred argument of the scoping unit.
            if (std::find(deferred_args.begin(), deferred_args.end(), name)
                    == deferred_args.end()) {
                diag.add(diag::Diagnostic(
                    "'" + name + "' is not a deferred argument of '"
                    + deferred_args_owner + "'",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.m_names[i].loc})}));
                throw SemanticAbort();
            }
            ASR::symbol_t *orig_decl = current_scope->get_symbol(name);
            if (orig_decl != nullptr) {
                // add_symbol asserts the name is free, so report the duplicate
                // here rather than letting invalid input reach the assertion.
                diag.add(diag::Diagnostic(
                    "Symbol is already declared in the same scope",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("redeclaration", {x.m_names[i].loc}),
                        diag::Label("original declaration",
                            {orig_decl->base.loc}, false)
                    }));
                throw SemanticAbort();
            }
            declare_deferred_procedure(name, iface_fn, x.m_names[i].loc);
        }
    }

    // R1634 (J3/26-007r1, 16.6.1): a requirement-specification is only a
    // deferred-arg-decl-stmt or an interface-block. A deferred type and a
    // deferred interface are other kinds of AST node, and a deferred constant
    // (R1618) is a Declaration node that carries the `deferred` attribute, so
    // any other type declaration, such as `integer :: c` or `type(t) :: c`,
    // declares something that is not a deferred argument and is rejected
    // here, where it is written. A statement without a type (an access
    // statement or another attribute statement) is not checked here.
    void check_requirement_specification(AST::decl_stmt_t &item,
            const std::string &requirement_name,
            const std::vector<std::string> &requirement_args) {
        if (!AST::is_a<AST::Declaration_t>(item)) return;
        AST::Declaration_t &decl = *AST::down_cast<AST::Declaration_t>(&item);
        if (decl.m_vartype == nullptr || is_deferred_const_decl(decl)) return;
        for (size_t i = 0; i < decl.n_syms; i++) {
            std::string name = to_lower(decl.m_syms[i].m_name);
            std::string msg;
            if (std::find(requirement_args.begin(), requirement_args.end(),
                    name) != requirement_args.end()) {
                msg = "'" + name + "' is a deferred argument of requirement '"
                      + requirement_name + "', so it must be declared as a"
                      " deferred type, a deferred constant or a deferred"
                      " procedure";
            } else {
                msg = "'" + name + "' is not a deferred argument of '"
                      + requirement_name + "'";
            }
            diag.add(diag::Diagnostic(msg, diag::Level::Error,
                diag::Stage::Semantic, {
                    diag::Label("", {decl.m_syms[i].loc})}));
            throw SemanticAbort();
        }
    }

    void visit_Requirement(const AST::Requirement_t &x) {
        IgnoreTkrScope ignore_tkr_scope(*this, false);
        // The Fortran 2028 working draft (J3/26-007r1) contradicts itself
        // here, so this is a deliberate choice, not a settled rule. R1605
        // lists `requirement-construct` as one of the things a template
        // construct may contain, while C1636 (16.6.1) says a requirement
        // construct shall only appear in the specification part of a main
        // program or module. The two cannot both hold. C1636 is followed
        // because rejecting is reversible, whereas accepting code the
        // standard may forbid creates a compatibility burden if J3 resolves
        // it the other way. A submodule and a subprogram are not in C1636's
        // list either, so a requirement is rejected there as well. If J3
        // resolves in favour of R1605, allow ScopingUnitKind::Template here.
        if (scoping_unit_kind != ScopingUnitKind::Module
                && scoping_unit_kind != ScopingUnitKind::Program) {
            diag.add(diag::Diagnostic(
                "a requirement can only be declared in the specification part "
                "of a main program or a module",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }
        RequirementScope requirement_scope(*this);
        ScopingUnitScope scoping_unit_scope(*this, ScopingUnitKind::Other);
        PendingAttributeScope pending_attribute_scope(*this);

        std::vector<std::string> requirement_args;
        for (size_t i=0; i<x.n_namelist; i++) {
            requirement_args.push_back(to_lower(x.m_namelist[i].m_arg));
        }
        DeferredArgScope deferred_arg_scope(*this, to_lower(x.m_name),
            requirement_args, true);

        SymbolTable *parent_scope = current_scope;
        TemplateLocalStateScope requirement_state(*this);

        SetChar args;
        args.reserve(al, x.n_namelist);
        {
            std::map<std::string, Location> seen_args;
            for (size_t i=0; i<x.n_namelist; i++) {
                std::string arg = to_lower(x.m_namelist[i].m_arg);
                auto it = seen_args.find(arg);
                if (it != seen_args.end()) {
                    diag.add(Diagnostic(
                        "Parameter '" + arg + "' is declared more than once in "
                        "requirement '" + to_lower(x.m_name) + "'",
                        Level::Error, Stage::Semantic, {
                            Label("first declared here", {it->second}),
                            Label("redeclared here", {x.m_namelist[i].loc})
                        }
                    ));
                    throw SemanticAbort();
                }
                seen_args[arg] = x.m_namelist[i].loc;
            }
        }
        for (size_t i=0; i<x.n_namelist; i++) {
            std::string arg = to_lower(x.m_namelist[i].m_arg);
            args.push_back(al, s2c(al, arg));
            current_procedure_args.push_back(arg);
        }

        Vec<ASR::require_instantiation_t*> reqs;
        reqs.reserve(al, x.n_items);
        // A REQUIRE statement whose actual argument is not one of this
        // requirement's parameters (an intrinsic or derived type, or a
        // constant expression) binds that actual into the requirement's
        // scope under its own name. Such a symbol is part of the requirement
        // reference, not a declaration of the requirement, so remember it
        // for the parameter check below.
        std::set<std::string> require_actuals;
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            if (AST::is_a<AST::Require_t>(*x.m_items[i])) {
                AST::Require_t *r = AST::down_cast<AST::Require_t>(x.m_items[i]);
                for (size_t i=0; i<r->n_reqs; i++) {
                    std::set<std::string> before;
                    for (auto &item: current_scope->get_scope()) {
                        before.insert(item.first);
                    }
                    visit_unit_require(*r->m_reqs[i]);
                    for (auto &item: current_scope->get_scope()) {
                        if (before.find(item.first) == before.end()) {
                            require_actuals.insert(item.first);
                        }
                    }
                    reqs.push_back(al, ASR::down_cast<ASR::require_instantiation_t>(tmp));
                    tmp = nullptr;
                }
            } else {
                check_requirement_specification(*x.m_items[i],
                    to_lower(x.m_name), requirement_args);
                this->visit_decl_stmt(*x.m_items[i]);
            }
        }
        for (size_t i=0; i<x.n_funcs; i++) {
            this->visit_program_unit(*x.m_funcs[i]);
        }
        validate_pending_contiguous();

        bool undeclared_arg = false;
        for (size_t i=0; i<x.n_namelist; i++) {
            std::string arg = to_lower(x.m_namelist[i].m_arg);
            if (!current_scope->get_symbol(arg)) {
                diag.add(Diagnostic(
                    "requirement argument '" + arg + "' has not been "
                    "declared in requirement '" + to_lower(x.m_name) + "'",
                    Level::Error, Stage::Semantic, {
                        Label("", {x.m_namelist[i].loc})
                    }
                ));
                undeclared_arg = true;
            }
            current_procedure_args.push_back(arg);
        }
        if (undeclared_arg) {
            throw SemanticAbort();
        }

        for (auto &item: current_scope->get_scope()) {
            // An abstract interface (NOTE 2 of 16.6.1, J3/26-007r1) is a
            // local entity of the requirement, not a deferred argument, so
            // its name does not have to be one of the requirement's
            // parameters.
            if (ASR::is_a<ASR::Function_t>(*item.second)
                    && ASRUtils::get_FunctionType(
                        ASR::down_cast<ASR::Function_t>(item.second))->m_deftype
                        == ASR::deftypeType::Interface) {
                continue;
            }
            std::string sym = item.first;
            bool defined = require_actuals.find(sym) != require_actuals.end();
            for (size_t i=0; i<x.n_namelist; i++) {
                std::string arg = to_lower(x.m_namelist[i].m_arg);
                if (sym.compare(arg) == 0) {
                    defined = true;
                }
            }
            if (!defined) {
                diag.add(diag::Diagnostic(
                    "Symbol " + sym + " is not declared in "
                    + to_lower(x.m_name) + "'s parameters",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.base.base.loc})}));
                throw SemanticAbort();
            }
        }

        add_overloaded_procedures();

        ASR::asr_t *req = ASR::make_Requirement_t(al, x.base.base.loc,
            current_scope, s2c(al, to_lower(x.m_name)), args.p, args.size(),
            reqs.p, reqs.size());

        parent_scope->add_symbol(to_lower(x.m_name), ASR::down_cast<ASR::symbol_t>(req));
    }

    void visit_Require(const AST::Require_t &x) {
        for (size_t i=0; i<x.n_reqs; i++) {
            visit_unit_require(*x.m_reqs[i]);
        }
    }

    void visit_UnitRequire(const AST::UnitRequire_t &x) {
        std::string require_name = to_lower(x.m_name);
        ASR::symbol_t *req0 = ASRUtils::symbol_get_past_external(
            current_scope->resolve_symbol(require_name));

        if (!req0 || !ASR::is_a<ASR::Requirement_t>(*req0)) {
            diag.add(diag::Diagnostic(
                "No requirement '" + require_name+ "' is defined",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }

        ASR::Requirement_t *req = ASR::down_cast<ASR::Requirement_t>(req0);

        // R1630: the arguments may be given by keyword, so match them against
        // the requirement's deferred-argument list before using them
        Vec<AST::decl_attribute_t*> ordered_args = match_instantiation_args(
            x.m_namelist, x.n_namelist, req->m_args, req->n_args,
            "The number of parameters passed to '" + require_name
                + "' is not correct", x.base.base.loc);

        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs;

        SetChar args;
        args.reserve(al, ordered_args.size());

        // The arguments are renamed in two passes. A deferred type of the
        // requirement may be referenced by any of its deferred procedures,
        // no matter where that type sits in the argument list, so every type
        // argument has to be bound into `type_subs` before the first
        // procedure argument is renamed. Doing both in a single pass leaves
        // `type_subs` incomplete for a procedure that precedes a type it
        // uses.
        //
        // Both passes walk `ordered_args`, not the namelist as written: a
        // keyword argument list is already permuted into deferred-argument
        // order by match_instantiation_args above, so index `i` corresponds
        // to `req->m_args[i]` either way.
        std::vector<std::string> req_args(ordered_args.size());
        std::vector<ASR::symbol_t*> param_syms(ordered_args.size());
        std::vector<bool> is_type_arg(ordered_args.size(), false);

        for (size_t i=0; i<ordered_args.size(); i++) {
            AST::decl_attribute_t *attr = ordered_args[i];

            std::string req_param = req->m_args[i];
            std::string req_arg = "";

            if (AST::is_a<AST::AttrName_t>(*attr)) {
                AST::AttrName_t *attr_name = AST::down_cast<AST::AttrName_t>(attr);
                req_arg = to_lower(attr_name->m_name);
                if (std::find(current_procedure_args.begin(),
                        current_procedure_args.end(),
                        req_arg) == current_procedure_args.end()
                        && !current_scope->get_symbol(req_arg)) {
                    diag.add(diag::Diagnostic(
                        "Parameter '" + req_arg + "' was not declared",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.base.base.loc})}));
                    throw SemanticAbort();
                }
            } else if (AST::is_a<AST::AttrType_t>(*attr)) {
                Vec<ASR::dimension_t> dims;
                dims.reserve(al, 0);
                ASR::symbol_t *type_declaration;
                ASR::ttype_t *ttype = determine_type(attr->base.loc, req_param,
                    attr, false, false, dims, nullptr, type_declaration, current_procedure_abi_type);

                req_arg = ASRUtils::type_to_str_fortran_symbol(ttype, type_declaration);
                // A REQUIRE statement passes instantiation arguments too
                // (16.5.5.1), so C1628 applies to them as well.
                ASR::symbol_t *req_param_sym = (req->m_symtab)->get_symbol(req_param);
                ASR::ttype_t *req_param_type = req_param_sym
                    ? ASRUtils::symbol_type(req_param_sym) : nullptr;
                if (req_param_type) {
                    ASR::symbol_t *arg_decl = nullptr;
                    if (ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(ttype))) {
                        arg_decl = type_declaration;
                    }
                    check_instantiation_arg_type(req_param_type, req_param, ttype,
                        arg_decl, attr->base.loc);
                }
                type_subs[req_param].first = ttype;
            } else if (AST::is_a<AST::AttrExpr_t>(*attr)) {
                // A REQUIRE statement passes instantiation arguments too
                // (R1630), so a constant expression corresponds to a
                // deferred constant of the requirement
                ASR::symbol_t *const_arg = make_instantiation_const_arg(
                    *AST::down_cast<AST::AttrExpr_t>(attr), req_param,
                    (req->m_symtab)->get_symbol(req_param), current_scope);
                req_arg = ASRUtils::symbol_name(const_arg);
            } else {
                diag.add(diag::Diagnostic(
                    "unsupported argument in require statement",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {attr->base.loc})}));
                throw SemanticAbort();
            }

            ASR::symbol_t *param_sym = (req->m_symtab)->get_symbol(req_param);
            req_args[i] = req_arg;
            param_syms[i] = param_sym;
            is_type_arg[i] = param_sym && ASR::is_a<ASR::Variable_t>(*param_sym);
            context_map[req_param] = req_arg;
            args.push_back(al, s2c(al, req_arg));
        }

        // Pass 1: the deferred types, completing `type_subs`.
        for (size_t i=0; i<ordered_args.size(); i++) {
            if (is_type_arg[i]) {
                rename_symbol(al, type_subs, current_scope, req_args[i], param_syms[i]);
            }
        }

        // Pass 2: the deferred procedures, whose signatures may mention any
        // of the types bound above.
        for (size_t i=0; i<ordered_args.size(); i++) {
            if (!is_type_arg[i]) {
                rename_symbol(al, type_subs, current_scope, req_args[i], param_syms[i]);
            }
        }

        // adding custom operators
        for (auto &item: req->m_symtab->get_scope()) {
            if (ASR::is_a<ASR::CustomOperator_t>(*item.second)) {
                ASR::CustomOperator_t *c_op = ASR::down_cast<ASR::CustomOperator_t>(item.second);

                // may not need to add new custom operators if another requires already got an interface
                Vec<ASR::symbol_t*> symbols;
                symbols.reserve(al, c_op->n_procs);
                for (size_t i=0; i<c_op->n_procs; i++) {
                    ASR::symbol_t *proc = c_op->m_procs[i];
                    std::string new_proc_name = context_map[ASRUtils::symbol_name(proc)];
                    proc = current_scope->resolve_symbol(new_proc_name);
                    symbols.push_back(al, proc);
                }

                ASR::symbol_t *new_c_op = ASR::down_cast<ASR::symbol_t>(ASR::make_CustomOperator_t(
                    al, c_op->base.base.loc, current_scope,
                    s2c(al, c_op->m_name), symbols.p, symbols.size(), c_op->m_access));
                current_scope->add_symbol(c_op->m_name, new_c_op);
            }
        }

        tmp = ASR::make_Require_t(al, x.base.base.loc, s2c(al, require_name),
            args.p, args.size());

        context_map.clear();
    }

    // C1603 and C1604 (J3/26-007r1, 16.1.1): if a template-specification is a
    // type declaration statement it shall specify the PARAMETER attribute, and
    // if it is a procedure declaration statement it shall not specify the
    // POINTER attribute. A template specification part can therefore not
    // declare a variable or a procedure pointer.
    //
    // Only the items between the `template` statement and `contains` are
    // template-specifications (R1606); the contained procedures are ordinary
    // subprogram bodies and may declare locals, so this is called from the loop
    // over the specification part only.
    //
    // A deferred argument declaration (R1615) is not a template-specification
    // either: `deferred type :: t` is a DerivedType node and `require ::` is a
    // Require node, so neither reaches here, and a deferred constant (R1618)
    // specifies PARAMETER, which C1618 requires and which returns below. A
    // plain declaration of a deferred argument used to be LFortran's spelling
    // of a deferred constant; it is rejected here, with the message that names
    // the standard spelling.
    void check_template_specification(AST::decl_stmt_t *item,
            const std::vector<std::string> &deferred_args) {
        if (!AST::is_a<AST::Declaration_t>(*item)) return;
        AST::Declaration_t &decl = *AST::down_cast<AST::Declaration_t>(item);
        // An access statement such as `private` or `public :: s` carries no
        // type, and is allowed by R1606.
        if (decl.m_vartype == nullptr) return;
        AST::AttrType_t *type = AST::is_a<AST::AttrType_t>(*decl.m_vartype)
            ? AST::down_cast<AST::AttrType_t>(decl.m_vartype) : nullptr;
        bool is_procedure_decl = type
            && type->m_type == AST::decl_typeType::TypeProcedure;
        bool has_parameter = false;
        bool has_pointer = false;
        for (size_t i = 0; i < decl.n_attributes; i++) {
            if (!AST::is_a<AST::SimpleAttribute_t>(*decl.m_attributes[i])) continue;
            AST::SimpleAttribute_t *sa = AST::down_cast<AST::SimpleAttribute_t>(
                decl.m_attributes[i]);
            if (sa->m_attr == AST::simple_attributeType::AttrParameter) {
                has_parameter = true;
            } else if (sa->m_attr == AST::simple_attributeType::AttrPointer) {
                has_pointer = true;
            }
        }
        if (is_procedure_decl ? !has_pointer : has_parameter) return;
        for (size_t i = 0; i < decl.n_syms; i++) {
            std::string name = to_lower(decl.m_syms[i].m_name);
            bool is_deferred_arg = std::find(deferred_args.begin(),
                deferred_args.end(), name) != deferred_args.end();
            std::string msg;
            if (is_deferred_arg && !is_procedure_decl) {
                msg = deferred_const_spelling_msg(name);
            } else if (is_procedure_decl) {
                msg = "a template specification part cannot declare a"
                      " procedure pointer, so '" + name + "' must not have the"
                      " pointer attribute";
            } else {
                msg = "a template specification part cannot declare a"
                      " variable, so '" + name + "' must have the parameter"
                      " attribute";
            }
            diag.add(diag::Diagnostic(msg, diag::Level::Error,
                diag::Stage::Semantic, {
                    diag::Label("", {decl.m_syms[i].loc})}));
            throw SemanticAbort();
        }
    }

    std::map<const AST::Template_t*, GenericTypePackageAST> generic_type_packages;

    // A generic derived type outside a module is not lowered to a package.
    void visit_TraitDerivedType(const AST::TraitDerivedType_t &x) {
        trait_error("generic derived types outside modules are not implemented yet",
            x.base.base.loc);
    }

    // The implementing type of an implements statement for the generic type
    // `name` repeats the type's parameter list: the same names, order and
    // constraints (a current prototype boundary).
    void check_generic_type_implements(const AST::Implements_t &x,
            const AST::TraitDerivedType_t &generic, const std::string &name) {
        if (!AST::is_a<AST::AttrGenericTypeParams_t>(*x.m_implementing_type)) {
            trait_error("this prototype requires the implements statement for generic "
                "type '" + name + "' to repeat its generic parameter list",
                x.m_implementing_type->base.loc);
        }
        auto *target = AST::down_cast<AST::AttrGenericTypeParams_t>(x.m_implementing_type);
        bool same = target->n_parameters == generic.n_parameters;
        auto resolved = [&](const AST::trait_parameter_t &parameter) {
            std::set<ASR::symbol_t*> traits;
            for (size_t i = 0; i < parameter.n_traits; i++) {
                if (is_any_type_constraint(parameter.m_traits[i].m_name)) continue;
                ASR::symbol_t *symbol = current_scope->resolve_symbol(
                    to_lower(parameter.m_traits[i].m_name));
                traits.insert(symbol ? ASRUtils::symbol_get_past_external(symbol) : nullptr);
            }
            return traits;
        };
        for (size_t i = 0; same && i < target->n_parameters; i++) {
            const auto &left = target->m_parameters[i];
            const auto &right = generic.m_parameters[i];
            same = to_lower(left.m_name) == to_lower(right.m_name) &&
                (left.n_member_types == 0) == (right.n_member_types == 0) &&
                resolved(left) == resolved(right);
            if (same && left.n_member_types) {
                auto a = resolve_type_set_members(left.m_member_types,
                    left.n_member_types, to_lower(left.m_name));
                auto b = resolve_type_set_members(right.m_member_types,
                    right.n_member_types, to_lower(right.m_name));
                same = a.size() == b.size();
                for (size_t k = 0; same && k < a.size(); k++) {
                    bool found = false;
                    for (size_t m = 0; !found && m < b.size(); m++) {
                        found = ASRUtils::type_set_members_equal(a[k], b[m]);
                    }
                    same = found;
                }
            }
            if (same) {
                auto a = resolve_trait_same_types(current_scope, left);
                auto b = resolve_trait_same_types(current_scope, right);
                same = a.size() == b.size();
                for (const auto &[declaration, type] : a) {
                    same = same && b.count(declaration) &&
                        ASRUtils::trait_type_argument_equal(type, b.at(declaration));
                }
            }
        }
        if (!same) {
            trait_error("this prototype requires the implements statement to repeat "
                "the generic parameters of '" + name + "' exactly",
                x.m_implementing_type->base.loc);
        }
    }

    // An initializer inherits the parameters of its generic type and declares
    // no generic parameters of its own; a method's own binders do not reuse
    // the names of its type's parameters (current prototype boundaries).
    void check_generic_type_procedure(const AST::program_unit_t &procedure,
            const AST::TraitDerivedType_t &generic, const std::string &name,
            const std::set<std::string> &initializers,
            const std::set<std::string> &binder_names) {
        if (!AST::is_a<AST::TraitProcedure_t>(procedure)) return;
        auto *method = AST::down_cast<AST::TraitProcedure_t>(&procedure);
        std::string procedure_name = to_lower(program_unit_name(procedure));
        if (initializers.count(procedure_name)) {
            bool inherited = method->n_parameters == generic.n_parameters;
            for (size_t j = 0; inherited && j < method->n_parameters; j++) {
                inherited = to_lower(method->m_parameters[j].m_name) ==
                    to_lower(generic.m_parameters[j].m_name);
            }
            trait_error(inherited
                ? "initializer '" + procedure_name + "' cannot declare the "
                    "generic parameters of its type '" + name +
                    "'; initializers inherit them"
                : "initializer '" + procedure_name + "' of generic type '" +
                    name + "' declares its own generic parameters; this "
                    "prototype does not support them",
                method->base.base.loc);
        }
        for (size_t j = 0; j < method->n_parameters; j++) {
            std::string binder = to_lower(method->m_parameters[j].m_name);
            if (binder_names.count(binder)) {
                trait_error("generic parameter '" + binder + "' of method '" +
                    procedure_name + "' reuses the name of a parameter of its "
                    "type '" + name + "'; this prototype does not support "
                    "shadowing a containing type's parameters",
                    method->m_parameters[j].loc);
            }
        }
    }

    // Each type argument of a generic parent satisfies the constraints of
    // its parameter: a parameter of the extending type has, for each trait
    // that constrains the parent's parameter, that trait or a trait that
    // extends it, and a concrete type has a visible conformance, unless its
    // unit declares the conformance later, when an instance of the parent
    // checks it (TD-45).
    void check_generic_parent_constraints(ASR::Template_t &parent,
            const Vec<ASR::generic_type_argument_t> &arguments, const std::string &name) {
        std::function<bool(ASR::symbol_t*, ASR::symbol_t*)> implies =
                [&](ASR::symbol_t *trait, ASR::symbol_t *required) {
            trait = ASRUtils::symbol_get_past_external(trait);
            if (trait == required) return true;
            if (!ASR::is_a<ASR::Trait_t>(*trait)) return false;
            auto *declaration = ASR::down_cast<ASR::Trait_t>(trait);
            for (size_t i = 0; i < declaration->n_parents; i++) {
                if (implies(declaration->m_parents[i], required)) return true;
            }
            return false;
        };
        std::string parent_name = ASRUtils::generic_type_definition(parent)->m_name;
        for (size_t i = 0; i < arguments.size(); i++) {
            ASR::symbol_t *parameter = parent.m_symtab->get_symbol(parent.m_args[i]);
            if (!ASRUtils::trait_associated_parameters(parent.m_symtab, parameter).empty()) {
                trait_error("extending generic type '" + parent_name + "', whose generic "
                    "parameter '" + std::string(parent.m_args[i]) + "' has constraints that "
                    "bind associated types, is not implemented yet", arguments[i].loc);
            }
            if (!ASR::is_a<ASR::TypeParameter_t>(*arguments[i].m_type)) {
                bool deferred = false;
                generic_type_argument_evidence(parent, i, {arguments[i].m_type,
                    arguments[i].m_type_declaration}, arguments[i].loc, &deferred);
                continue;
            }
            auto *binder = ASR::down_cast<ASR::TypeParameter_t>(arguments[i].m_type);
            auto own = ASRUtils::trait_parameter_traits(
                current_scope->get_symbol(binder->m_param));
            for (auto *required : ASRUtils::trait_parameter_traits(parameter)) {
                required = ASRUtils::symbol_get_past_external(required);
                bool satisfied = false;
                for (auto *trait : own) satisfied = satisfied || implies(trait, required);
                if (!satisfied) {
                    trait_error("generic parameter '" + std::string(binder->m_param) +
                        "' of '" + name + "' does not satisfy the constraint '" +
                        ASRUtils::symbol_name(required) + "' of the generic parameter '" +
                        std::string(parent.m_args[i]) + "' of '" + parent_name + "'",
                        arguments[i].loc);
                }
            }
        }
    }

    // A generic derived type and the procedures that depend on its parameters
    // form a package: a Template whose binders are the type's parameters and
    // whose symbol of the type's name is the definition. Instances are created
    // where the type is used with concrete type arguments.
    void visit_generic_type_package(const AST::Template_t &x,
            const GenericTypePackageAST &package) {
        const AST::TraitDerivedType_t &generic = *package.definition;
        const AST::DerivedType_t &type = generic_type_definition(generic);
        std::string name = to_lower(type.m_name);
        warn_traits_extension(generic.base.base.loc);
        if (type.n_namelist) {
            trait_error("a generic derived type cannot have kind or length type "
                "parameters", generic.base.base.loc);
        }
        SymbolTable *parent_scope = current_scope;
        if (parent_scope->get_symbol(name)) {
            trait_error("DerivedType already defined", generic.base.base.loc);
        }
        SymbolTable *scope = al.make_new<SymbolTable>(parent_scope);
        Vec<char*> args;
        args.reserve(al, generic.n_parameters);
        std::set<std::string> binder_names;
        Vec<ASR::symbol_t*> binders;
        binders.reserve(al, generic.n_parameters);
        for (size_t i = 0; i < generic.n_parameters; i++) {
            const auto &parameter = generic.m_parameters[i];
            std::string binder = to_lower(parameter.m_name);
            if (scope->get_symbol(binder) || binder == name) {
                trait_error("duplicate generic type parameter '" + binder + "'",
                    parameter.loc);
            }
            // `{Trait :: P}` declares a trait parameter (E1).
            bool trait_parameter = !parameter.n_member_types && parameter.n_traits &&
                is_trait_meta_constraint(to_lower(parameter.m_traits[0].m_name));
            ASR::ttype_t *binder_type = ASRUtils::TYPE(ASR::make_TypeParameter_t(al,
                parameter.loc, s2c(al, binder), trait_parameter
                    ? ASR::deferred_type_attrType::TraitParameter
                    : ASR::deferred_type_attrType::NonExtensible, false));
            ASR::symbol_t *declaration = ASR::down_cast<ASR::symbol_t>(
                ASRUtils::make_Variable_t_util(al, parameter.loc, scope,
                    s2c(al, binder), nullptr, 0, ASRUtils::intent_in, nullptr, nullptr,
                    ASR::storage_typeType::Default, binder_type, nullptr,
                    ASR::abiType::Source, ASR::accessType::Public,
                    ASR::presenceType::Required, false));
            scope->add_symbol(binder, declaration);
            args.push_back(al, s2c(al, binder));
            binder_names.insert(binder);
            binders.push_back(al, declaration);
        }
        ASR::Template_t *generic_package = ASR::down_cast2<ASR::Template_t>(
            ASR::make_Template_t(al, x.base.base.loc, scope, s2c(al, name),
                args.p, args.size(), nullptr, 0));
        parent_scope->add_symbol(name, &generic_package->base);
        current_scope = scope;
        bool storage_save = default_storage_save;
        default_storage_save = false;
        auto errors = [&]() {
            return std::count_if(diag.diagnostics.begin(), diag.diagnostics.end(),
                [](const diag::Diagnostic &d) { return d.level == diag::Level::Error; });
        };
        auto initial_errors = errors();
        // A package with an error is diagnosed completely and then discarded,
        // so that no partial definition reaches later phases.
        auto discard = [&]() {
            current_scope = parent_scope;
            default_storage_save = storage_save;
            parent_scope->erase_symbol(name);
            invalid_type_adoption_scopes.erase(scope);
            pending_type_initializers.erase(std::remove_if(
                pending_type_initializers.begin(), pending_type_initializers.end(),
                [&](const TypeInitializer &binding) { return binding.scope == scope; }),
                pending_type_initializers.end());
            for (auto &entry : generic_procedures) {
                entry.second.erase(std::remove_if(entry.second.begin(), entry.second.end(),
                    [&](const GenericSpecific &specific) { return specific.scope == scope; }),
                    entry.second.end());
            }
        };
        std::vector<std::vector<ASR::symbol_t*>> parameter_traits(generic.n_parameters);
        try {
            for (size_t i = 0; i < generic.n_parameters; i++) {
                const auto &parameter = generic.m_parameters[i];
                Vec<ASR::ttype_t*> members;
                members.reserve(al, 0);
                if (parameter.n_member_types) {
                    members = resolve_type_set_members(parameter.m_member_types,
                        parameter.n_member_types, to_lower(parameter.m_name));
                }
                // An unconstrained parameter, `{U}` or `{AnyType :: U}`, admits
                // any type: it has no constraint and its arguments no evidence.
                size_t n_traits = constraint_trait_count(parameter);
                for (size_t j = 0; !parameter.n_member_types && j < parameter.n_traits; j++) {
                    std::string trait_name = to_lower(parameter.m_traits[j].m_name);
                    if (is_any_type_constraint(trait_name)) continue;
                    for (size_t k = 0; k < i; k++) {
                        if (to_lower(generic.m_parameters[k].m_name) == trait_name &&
                                ASRUtils::trait_parameter_binder(binders[k])) {
                            trait_error("conformance constraints of generic derived types "
                                "are not implemented yet", parameter.loc);
                        }
                    }
                    if (is_trait_meta_constraint(trait_name)) {
                        if (j != 0 || parameter.n_traits != 1 ||
                                parameter.m_traits[0].n_bindings) {
                            trait_error("the meta-trait AnyTrait cannot be combined with "
                                "other constraints", parameter.loc);
                        }
                        continue;
                    }
                    ASR::symbol_t *symbol = scope->resolve_symbol(trait_name);
                    // Bare intrinsic keywords remain names in the AST. A
                    // visible trait wins; an explicit kind takes the type-set path.
                    if (!symbol || !ASR::is_a<ASR::Trait_t>(
                            *ASRUtils::symbol_get_past_external(symbol))) {
                        if (auto *member = bare_type_set_member(trait_name, parameter.loc)) {
                            if (n_traits != 1) {
                                trait_error("type-set trait composition is not implemented "
                                    "yet", parameter.loc);
                            }
                            members = resolve_type_set_members(&member, 1,
                                to_lower(parameter.m_name));
                            continue;
                        }
                    }
                    auto *trait = resolve_trait(parameter.m_traits[j].m_name, parameter.loc);
                    if (trait->m_kind == ASR::trait_kindType::IntrinsicTypeSet &&
                            n_traits != 1) {
                        trait_error("type-set trait composition is not implemented yet",
                            parameter.loc);
                    }
                    parameter_traits[i].push_back(scope->resolve_symbol(trait_name));
                }
                if (members.size()) {
                    std::string trait_name = scope->get_unique_name(
                        "__type_set_" + to_lower(parameter.m_name));
                    auto *trait_scope = al.make_new<SymbolTable>(scope);
                    ASR::symbol_t *trait = ASR::down_cast<ASR::symbol_t>(ASR::make_Trait_t(
                        al, parameter.loc, trait_scope, s2c(al, trait_name), nullptr, 0,
                        ASR::accessType::Private, ASR::trait_kindType::IntrinsicTypeSet,
                        members.p, members.size(), nullptr, 0, nullptr, 0, nullptr));
                    scope->add_symbol(trait_name, trait);
                    parameter_traits[i].push_back(trait);
                }
            }
            for (const auto &foreign : package.foreign) {
                trait_error("procedure '" + std::get<0>(foreign) + "' depends on the generic "
                    "parameters of '" + std::get<1>(foreign) + "'; this prototype binds such "
                    "a procedure to exactly one generic type", std::get<2>(foreign));
            }
            // A procedure bound to the type that does not use its parameters
            // stays outside the package; binding one is not implemented.
            auto independent_binding = [&](const std::string &procedure,
                    const Location &binding_loc) {
                trait_error("binding procedure '" + procedure + "', which does not "
                    "depend on the generic parameters of '" + name + "', to the generic "
                    "type is not implemented yet", binding_loc);
            };
            for (const auto &independent : package.independent) {
                independent_binding(independent.first, independent.second);
            }
            for (size_t i = 0; i < type.n_contains; i++) {
                const AST::procedure_decl_t &binding = *type.m_contains[i];
                std::string kind;
                if (AST::is_a<AST::GenericOperator_t>(binding) ||
                        AST::is_a<AST::GenericDefinedOperator_t>(binding) ||
                        AST::is_a<AST::GenericAssignment_t>(binding) ||
                        AST::is_a<AST::GenericName_t>(binding) ||
                        AST::is_a<AST::GenericWrite_t>(binding) ||
                        AST::is_a<AST::GenericRead_t>(binding)) {
                    kind = "GENERIC bindings";
                } else if (AST::is_a<AST::DerivedTypeProc_t>(binding)) {
                    auto *procedure = AST::down_cast<AST::DerivedTypeProc_t>(&binding);
                    for (size_t j = 0; j < procedure->n_attr; j++) {
                        if (AST::is_a<AST::SimpleAttribute_t>(*procedure->m_attr[j]) &&
                                AST::down_cast<AST::SimpleAttribute_t>(
                                    procedure->m_attr[j])->m_attr ==
                                    AST::simple_attributeType::AttrDeferred) {
                            kind = "DEFERRED bindings";
                        }
                    }
                }
                if (!kind.empty()) {
                    trait_error(kind + " of a generic derived type are not implemented yet",
                        binding.base.loc);
                }
            }
            std::map<std::string, bool> bound;
            generic_type_bound_procedures(type.m_contains, type.n_contains, bound);
            for (auto *implements : package.implements) {
                generic_type_bound_procedures(implements->m_procedures,
                    implements->n_procedures, bound);
            }
            std::set<std::string> initializers;
            for (const auto &entry : bound) {
                if (entry.second) initializers.insert(entry.first);
            }
            for (size_t i = 0; i < x.n_contains; i++) {
                check_generic_type_procedure(*x.m_contains[i], generic, name,
                    initializers, binder_names);
            }
            ClassProcedureScope class_procedure_scope(*this);
            ContainedProcedureScope contained_procedures(*this, x.m_contains, x.n_contains);
            contained_procedures.is_template = true;
            visit_DerivedType(type);
            ASR::symbol_t *definition_symbol = scope->get_symbol(name);
            LCOMPILERS_ASSERT(definition_symbol &&
                ASR::is_a<ASR::Struct_t>(*definition_symbol));
            ASR::Struct_t *definition = ASR::down_cast<ASR::Struct_t>(definition_symbol);
            definition->m_generic = ASR::down_cast<ASR::struct_generic_t>(
                ASR::make_GenericTypeDefinition_t(al, generic.base.base.loc,
                    binders.p, binders.size(), nullptr, 0));
            // Populate members of any self-referential symbolic instances
            // created while the type's own components were being declared
            // (e.g. `type(Node{U, T}), allocatable :: next`).
            populate_deferred_symbolic_instances(scope, *definition,
                generic.base.base.loc);
            // The nominal definition is now available to an equality such as
            // ISubject(ObsType=Display{U}); no symbolic instance is created.
            ASR::Template_t *parent_package = definition->m_parent
                ? ASRUtils::generic_type_package(ASRUtils::get_asr_owner(
                    ASRUtils::symbol_get_past_external(definition->m_parent)))
                : nullptr;
            if (definition->m_parent && !parent_package) {
                trait_error("extending a type by a generic derived type is not "
                    "implemented yet", generic.base.base.loc);
            }
            for (size_t i = 0; i < generic.n_parameters; i++) {
                const auto &parameter = generic.m_parameters[i];
                auto same_types = resolve_trait_same_types(scope, parameter);
                add_trait_parameter_constraints(scope, binders[i], parameter_traits[i],
                    parameter.loc, true, same_types);
            }
            check_generic_interface_instances(scope);
            // The type arguments of a generic parent (TD-45).
            if (parent_package) {
                const AST::AttrExtends_t *extends = nullptr;
                for (size_t i = 0; i < type.n_attrtype; i++) {
                    if (AST::is_a<AST::AttrExtends_t>(*type.m_attrtype[i])) {
                        extends = AST::down_cast<AST::AttrExtends_t>(type.m_attrtype[i]);
                    }
                }
                LCOMPILERS_ASSERT(extends);
                Vec<ASR::generic_type_argument_t> parent_arguments =
                    generic_parent_arguments(*parent_package, *extends);
                check_generic_parent_constraints(*parent_package, parent_arguments, name);
                auto *metadata = ASR::down_cast<ASR::GenericTypeDefinition_t>(
                    definition->m_generic);
                metadata->m_parent_arguments = parent_arguments.p;
                metadata->n_parent_arguments = parent_arguments.size();
            }
            std::set<std::string> cond_only_procs = generic_conditional_only_procedures(package);
            for (auto *implements : package.implements) {
                check_generic_type_implements(*implements, generic, name);
                if (implements->n_with_constraints > 0) continue;
                for (size_t i = 0; i < implements->n_procedures; i++) {
                    if (!AST::is_a<AST::InitialProcedure_t>(*implements->m_procedures[i])) {
                        continue;
                    }
                    auto *initial = AST::down_cast<AST::InitialProcedure_t>(
                        implements->m_procedures[i]);
                    for (size_t j = 0; j < initial->n_names; j++) {
                        std::string procedure = to_lower(initial->m_names[j]);
                        pending_type_initializers.push_back({scope, definition->m_symtab,
                            name, procedure, initial->base.base.loc});
                        generic_procedures[name].push_back(
                            {procedure, initial->base.base.loc, scope});
                    }
                }
                visit_Implements(*implements);
            }
            for (size_t i = 0; i < x.n_contains; i++) {
                const char *proc_name = program_unit_name(*x.m_contains[i]);
                if (proc_name && cond_only_procs.count(to_lower(proc_name))) continue;
                try {
                    visit_program_unit(*x.m_contains[i]);
                } catch (SemanticAbort &e) {
                    current_scope = scope;
                    if (!compiler_options.continue_compilation) throw e;
                }
            }
            auto bindings = class_procedures.find(name);
            if (bindings != class_procedures.end()) {
                for (auto &binding : bindings->second) {
                    auto procedure = binding.second.find("procedure");
                    if (procedure == binding.second.end()) continue;
                    ASR::symbol_t *target = scope->resolve_symbol(
                        to_lower(procedure->second.name));
                    if (target && ASRUtils::symbol_parent_symtab(target) != scope) {
                        independent_binding(to_lower(procedure->second.name),
                            procedure->second.loc);
                    }
                }
            }
            bind_inherent_implements();
            add_class_procedures();
            complete_trait_implementations();
            // Conditional extensions and conditional conformances (`implements ... with ...`).
            size_t ext_idx = 0;
            std::set<std::string> seen_ext_binding_names;
            for (auto *implements : package.implements) {
                if (implements->n_with_constraints == 0) continue;
                warn_traits_extension(implements->base.base.loc);
                // Validate and resolve the `with` constraints against `generic`'s parameters.
                std::vector<std::vector<ASR::symbol_t*>> ext_traits = parameter_traits;
                for (size_t wi = 0; wi < implements->n_with_constraints; wi++) {
                    const auto &wp = implements->m_with_constraints[wi];
                    std::string wp_name = to_lower(wp.m_name);
                    size_t param_idx = generic.n_parameters;
                    for (size_t pi = 0; pi < generic.n_parameters; pi++) {
                        if (to_lower(generic.m_parameters[pi].m_name) == wp_name) {
                            param_idx = pi;
                            break;
                        }
                    }
                    if (param_idx == generic.n_parameters) {
                        trait_error("parameter '" + wp_name + "' in with clause is not a "
                            "generic parameter of '" + name + "'", wp.loc);
                    }
                    if (wp.n_member_types > 0) {
                        trait_error("type-set constraints in with clauses are not "
                            "implemented yet", wp.loc);
                    }
                    if (wp.n_traits == 0) {
                        trait_error("with clause for parameter '" + wp_name +
                            "' must specify at least one trait constraint", wp.loc);
                    }
                    for (size_t tj = 0; tj < wp.n_traits; tj++) {
                        std::string trait_name = to_lower(wp.m_traits[tj].m_name);
                        if (is_any_type_constraint(trait_name)) {
                            trait_error("with clause for parameter '" + wp_name +
                                "' must specify a stronger trait constraint", wp.loc);
                        }
                        if (wp.m_traits[tj].n_bindings > 0) {
                            trait_error("associated-type constraints in with clauses are not "
                                "implemented yet", wp.loc);
                        }
                        resolve_trait(wp.m_traits[tj].m_name, wp.loc);
                        ASR::symbol_t *tsym = scope->resolve_symbol(trait_name);
                        if (tsym && std::find(ext_traits[param_idx].begin(),
                                ext_traits[param_idx].end(), tsym) == ext_traits[param_idx].end()) {
                            ext_traits[param_idx].push_back(tsym);
                        }
                    }
                }
                SymbolTable *ext_scope = al.make_new<SymbolTable>(scope);
                std::string ext_name = "__extension_" + std::to_string(ext_idx++);
                auto *ext = ASR::down_cast2<ASR::GenericTypeExtension_t>(
                    ASR::make_GenericTypeExtension_t(al, implements->base.base.loc,
                        ext_scope, s2c(al, ext_name), nullptr, 0));
                scope->add_symbol(ext_name, &ext->base);
                current_scope = ext_scope;
                // Shadow binders in ext_scope so TraitConstraints live in the binder's scope.
                Vec<ASR::symbol_t*> ext_binders;
                ext_binders.reserve(al, generic.n_parameters);
                for (size_t pi = 0; pi < generic.n_parameters; pi++) {
                    const auto &parameter = generic.m_parameters[pi];
                    std::string binder = to_lower(parameter.m_name);
                    bool trait_parameter = !parameter.n_member_types && parameter.n_traits &&
                        is_trait_meta_constraint(to_lower(parameter.m_traits[0].m_name));
                    ASR::ttype_t *binder_type = ASRUtils::TYPE(ASR::make_TypeParameter_t(al,
                        parameter.loc, s2c(al, binder), trait_parameter
                            ? ASR::deferred_type_attrType::TraitParameter
                            : ASR::deferred_type_attrType::NonExtensible, false));
                    ASR::symbol_t *decl = ASR::down_cast<ASR::symbol_t>(
                        ASRUtils::make_Variable_t_util(al, parameter.loc, ext_scope,
                            s2c(al, binder), nullptr, 0, ASRUtils::intent_in, nullptr, nullptr,
                            ASR::storage_typeType::Default, binder_type, nullptr,
                            ASR::abiType::Source, ASR::accessType::Public,
                            ASR::presenceType::Required, false));
                    ext_scope->add_symbol(binder, decl);
                    ext_binders.push_back(al, decl);
                }
                for (size_t pi = 0; pi < generic.n_parameters; pi++) {
                    const auto &parameter = generic.m_parameters[pi];
                    auto same_types = resolve_trait_same_types(ext_scope, parameter);
                    add_trait_parameter_constraints(ext_scope, ext_binders[pi], ext_traits[pi],
                        parameter.loc, true, same_types);
                }
                // Visit procedures bound by this conditional implements that are conditional-only.
                std::map<std::string, bool> ext_bound_procs;
                generic_type_bound_procedures(implements->m_procedures,
                    implements->n_procedures, ext_bound_procs);
                for (size_t ci = 0; ci < x.n_contains; ci++) {
                    const char *proc_name = program_unit_name(*x.m_contains[ci]);
                    if (!proc_name) continue;
                    std::string lowered = to_lower(proc_name);
                    if (!cond_only_procs.count(lowered) || !ext_bound_procs.count(lowered)) {
                        continue;
                    }
                    try {
                        visit_program_unit(*x.m_contains[ci]);
                    } catch (SemanticAbort &e) {
                        current_scope = ext_scope;
                        if (!compiler_options.continue_compilation) throw e;
                    }
                }
                if (implements->n_traits == 0) {
                    check_inherent_implements(*implements);
                    Vec<ASR::generic_extension_binding_t> ext_bindings;
                    ext_bindings.reserve(al, implements->n_procedures);
                    for (size_t bi = 0; bi < implements->n_procedures; bi++) {
                        if (!AST::is_a<AST::DerivedTypeProc_t>(*implements->m_procedures[bi])) {
                            trait_error("only procedure bindings are supported in a conditional "
                                "implements extension", implements->m_procedures[bi]->base.loc);
                        }
                        auto *decl = AST::down_cast<AST::DerivedTypeProc_t>(
                            implements->m_procedures[bi]);
                        bool is_nopass = false;
                        char *explicit_self_arg = nullptr;
                        ASR::accessType access = ASR::accessType::Public;
                        for (size_t ai = 0; ai < decl->n_attr; ai++) {
                            AST::decl_attribute_t *attr = decl->m_attr[ai];
                            if (AST::is_a<AST::AttrPass_t>(*attr)) {
                                auto *pass = AST::down_cast<AST::AttrPass_t>(attr);
                                if (pass->m_name) explicit_self_arg = s2c(al, to_lower(pass->m_name));
                            } else if (AST::is_a<AST::SimpleAttribute_t>(*attr)) {
                                auto sa = AST::down_cast<AST::SimpleAttribute_t>(attr)->m_attr;
                                if (sa == AST::simple_attributeType::AttrNoPass) is_nopass = true;
                                else if (sa == AST::simple_attributeType::AttrPrivate)
                                    access = ASR::accessType::Private;
                            }
                        }
                        for (size_t si = 0; si < decl->n_symbols; si++) {
                            auto *use_sym = AST::down_cast<AST::UseSymbol_t>(decl->m_symbols[si]);
                            std::string bname = to_lower(use_sym->m_local_rename
                                ? use_sym->m_local_rename : use_sym->m_remote_sym);
                            std::string pname = to_lower(use_sym->m_remote_sym);
                            if (definition->m_symtab->get_symbol(bname) ||
                                    !seen_ext_binding_names.insert(bname).second) {
                                trait_error("duplicate binding '" + bname + "' for type '" +
                                    name + "'", decl->base.base.loc);
                            }
                            ASR::symbol_t *proc = ext_scope->resolve_symbol(pname);
                            ASR::Function_t *fn = proc ? ASRUtils::trait_method_function(proc) : nullptr;
                            if (!proc || !fn) {
                                trait_error("procedure '" + pname + "' is not defined",
                                    decl->base.base.loc);
                            }
                            char *binding_self_arg = explicit_self_arg;
                            if (!is_nopass) {
                                if (fn->n_args == 0) {
                                    trait_error("passed-object binding '" + bname +
                                        "' requires at least one dummy argument",
                                        decl->base.base.loc);
                                }
                                ASR::Variable_t *pass_var = nullptr;
                                if (binding_self_arg) {
                                    for (size_t argi = 0; argi < fn->n_args; argi++) {
                                        ASR::Variable_t *v = ASRUtils::EXPR2VAR(fn->m_args[argi]);
                                        if (std::string(v->m_name) == binding_self_arg) {
                                            pass_var = v;
                                            break;
                                        }
                                    }
                                    if (!pass_var) {
                                        trait_error("passed-object dummy argument '" +
                                            std::string(binding_self_arg) + "' not found in "
                                            "procedure '" + pname + "'", decl->base.base.loc);
                                    }
                                } else {
                                    pass_var = ASRUtils::EXPR2VAR(fn->m_args[0]);
                                    binding_self_arg = pass_var->m_name;
                                }
                                ASR::symbol_t *pass_decl = pass_var->m_type_declaration
                                    ? ASRUtils::symbol_get_past_external(pass_var->m_type_declaration)
                                    : nullptr;
                                if (pass_decl != &definition->base) {
                                    trait_error("passed-object dummy argument '" +
                                        std::string(binding_self_arg) + "' of binding '" + bname +
                                        "' must have type '" + name + "'", decl->base.base.loc);
                                }
                            } else {
                                binding_self_arg = nullptr;
                            }
                            ASR::generic_extension_binding_t binding;
                            binding.loc = decl->base.base.loc;
                            binding.m_name = s2c(al, bname);
                            binding.m_self_argument = binding_self_arg;
                            binding.m_proc_name = s2c(al, pname);
                            binding.m_proc = proc;
                            binding.m_abi = ASR::abiType::Source;
                            binding.m_is_deferred = false;
                            binding.m_is_nopass = is_nopass;
                            binding.m_access = access;
                            ext_bindings.push_back(al, binding);
                        }
                    }
                    ext->m_bindings = ext_bindings.p;
                    ext->n_bindings = ext_bindings.size();
                } else {
                    complete_trait_implementation(*implements);
                }
                current_scope = scope;
            }
        } catch (const SemanticAbort &) {
            discard();
            throw;
        }
        if (errors() > initial_errors || invalid_type_adoption_scopes.count(scope)) {
            discard();
            throw SemanticAbort();
        }
        current_scope = parent_scope;
        default_storage_save = storage_save;
        tmp = nullptr;
    }

    void visit_Template(const AST::Template_t &x){
        IgnoreTkrScope ignore_tkr_scope(*this, false);
        auto package = generic_type_packages.find(&x);
        if (package != generic_type_packages.end()) {
            visit_generic_type_package(x, package->second);
            return;
        }
        // C1601 (J3/26-007r1, 16.1.1): a template construct shall only appear
        // in the specification part of a main program, a module or a template
        // construct. A submodule is deliberately not in that list.
        if (scoping_unit_kind != ScopingUnitKind::Module
                && scoping_unit_kind != ScopingUnitKind::Program
                && scoping_unit_kind != ScopingUnitKind::Template) {
            diag.add(diag::Diagnostic(
                "a template can only be declared in the specification part of "
                "a main program, a module or another template",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }
        ScopingUnitScope scoping_unit_scope(*this, ScopingUnitKind::Template);
        PendingAttributeScope pending_attribute_scope(*this);
        TemplateDefinitionScope template_definition_scope(*this, true);
        std::string template_name = to_lower(std::string(x.m_name));
        std::vector<std::string> template_args;
        for (size_t i=0; i<x.n_namelist; i++) {
            template_args.push_back(to_lower(x.m_namelist[i]));
        }
        DeferredArgScope deferred_arg_scope(*this, template_name, template_args, true);
        SymbolTable *parent_scope = current_scope;
        TemplateLocalStateScope template_state(*this);
        is_template = true;
        ContainedProcedureScope contained_procedures(*this, x.m_contains, x.n_contains);
        contained_procedures.is_template = true;
        // The type-bound procedures and generic bindings of the derived types
        // declared in the template are added in the template's scope; those
        // of the host's types are added once the host is complete.
        ClassProcedureScope class_procedure_scope(*this);
        GenericClassProcedureScope generic_class_procedure_scope(*this);
        DeferredProcedureComponentValueScope deferred_component_value_scope(*this);

        std::vector<std::string> deferred_args;
        for (size_t i=0; i<x.n_namelist; i++) {
            deferred_args.push_back(to_lower(x.m_namelist[i]));
            current_procedure_args.push_back(deferred_args.back());
        }

        Vec<ASR::require_instantiation_t*> reqs;
        reqs.reserve(al, x.n_items);
        // For interface and type parameters (derived type)
        //
        // Recover per item, as the module visitor does. The Template symbol is
        // only added at the end of this function, so letting a SemanticAbort
        // escape would leave the module without it while --continue-compilation
        // carries on -- and the body visitor would then have no template to
        // visit the body of.
        for (size_t i=0; i<x.n_items; i++) {
            if (!AST::is_kind(*x.m_items[i], AST::DeclStmtKind::Declaration)) continue;
            try {
                check_template_specification(x.m_items[i], deferred_args);
                if (AST::is_a<AST::Require_t>(*x.m_items[i])) {
                    AST::Require_t *r = AST::down_cast<AST::Require_t>(x.m_items[i]);
                    for (size_t i=0; i<r->n_reqs; i++) {
                        visit_unit_require(*r->m_reqs[i]);
                        reqs.push_back(al, ASR::down_cast<ASR::require_instantiation_t>(tmp));
                        tmp = nullptr;
                    }
                } else {
                    this->visit_decl_stmt(*x.m_items[i]);
                }
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
            }
        }

        // The deferred arguments are not dummy arguments of the template's
        // procedures, whose entities of the same name are local.
        validate_pending_contiguous();
        current_procedure_args.clear();
        for (size_t i=0; i<x.n_contains; i++) {
            SymbolTable *template_scope = current_scope;
            try {
                visit_program_unit(*x.m_contains[i]);
            } catch (SemanticAbort &e) {
                if ( !compiler_options.continue_compilation ) throw e;
                // An abort in the declarations of a procedure leaves its scope
                // current.
                current_scope = template_scope;
            }
        }
        // A procedure dummy of a template procedure can take its interface
        // from a procedure of the template defined after it.
        resolve_proc_pointer_placeholders();

        SetChar args;
        args.reserve(al, x.n_namelist);
        for (size_t i=0; i<x.n_namelist; i++) {
            std::string arg = to_lower(x.m_namelist[i]);
            args.push_back(al, s2c(al, arg));
            ASR::symbol_t *s = current_scope->get_symbol(arg);
            if (!s) {
                diag.add(diag::Diagnostic(
                    "Template argument " + arg  + " has not been"
                    " declared in template specification.",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x.base.base.loc})}));
                throw SemanticAbort();
            }
        }

        add_overloaded_procedures();
        add_class_procedures();
        add_generic_class_procedures();
        add_procedure_generic_class_procedures();
        try {
            add_assignment_procedures();
        } catch (SemanticAbort &) {
            if (!compiler_options.continue_compilation) throw;
        }

        ASR::asr_t *temp = ASR::make_Template_t(al, x.base.base.loc,
            current_scope, s2c(al, template_name), args.p, args.size(), reqs.p, reqs.size());

        parent_scope->add_symbol(template_name, ASR::down_cast<ASR::symbol_t>(temp));
        SymbolTable *template_scope = current_scope;
        current_scope = parent_scope;

        // The specification part of the template itself, checked once the
        // template is complete; `template_state` restores the enclosing
        // context on either exit.
        check_no_save_in_template(template_scope);
    }

    // C1628 of the Fortran 2028 working draft (J3/26-007r1, 16.5.5.2): "A
    // type-spec that is a instantiation-arg shall specify an extensible type if
    // its corresponding deferred type has the EXTENSIBLE attribute. It shall not
    // specify an abstract type unless its corresponding deferred type has the
    // ABSTRACT attribute." `deferred_attr` is the effective attribute of the
    // deferred type, in which Abstract already implies Extensible (16.4.1.2
    // paragraph 2). `arg_decl` is the derived type the instantiation argument
    // names, or nullptr when the argument is not of derived type.
    void check_instantiation_arg_type(ASR::ttype_t *param_type,
            const std::string &param, ASR::ttype_t *arg_type,
            ASR::symbol_t *arg_decl, const Location &loc) {
        if (!param_type || !ASRUtils::is_type_parameter(*param_type)) return;
        ASR::deferred_type_attrType deferred_attr = ASR::down_cast<ASR::TypeParameter_t>(
            ASRUtils::get_type_parameter(
                ASRUtils::type_get_past_pointer(param_type)))->m_deferred_attr;
        ASR::Struct_t *st = nullptr;
        if (arg_decl) {
            ASR::symbol_t *arg_sym = ASRUtils::symbol_get_past_external(arg_decl);
            if (ASR::is_a<ASR::Struct_t>(*arg_sym)) {
                st = ASR::down_cast<ASR::Struct_t>(arg_sym);
            }
        }
        // 7.5.7 paragraph 1: a derived type that has neither the BIND attribute
        // nor the SEQUENCE attribute is an extensible type. Nothing else is, so
        // an intrinsic type never satisfies the EXTENSIBLE requirement.
        bool arg_is_extensible = st != nullptr && !st->m_is_sequence
            && st->m_abi != ASR::abiType::BindC;
        std::string arg_str = ASRUtils::type_to_str_fortran_symbol(arg_type, arg_decl);
        if (deferred_attr != ASR::deferred_type_attrType::NonExtensible
                && !arg_is_extensible) {
            diag.add(diag::Diagnostic(
                "deferred type '" + param + "' is extensible, so its instantiation "
                "argument must be an extensible derived type, not " + arg_str,
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {loc})}));
            throw SemanticAbort();
        }
        if (deferred_attr != ASR::deferred_type_attrType::Abstract
                && st != nullptr && st->m_is_abstract) {
            diag.add(diag::Diagnostic(
                "deferred type '" + param + "' is not abstract, so its "
                "instantiation argument must not be the abstract type " + arg_str,
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {loc})}));
            throw SemanticAbort();
        }
    }

    // The specific procedures of a generic spec or a named generic interface.
    static void get_generic_procs(ASR::symbol_t *generic,
            ASR::symbol_t **&procs, size_t &n_procs) {
        if (ASR::is_a<ASR::CustomOperator_t>(*generic)) {
            ASR::CustomOperator_t *op = ASR::down_cast<ASR::CustomOperator_t>(generic);
            procs = op->m_procs;
            n_procs = op->n_procs;
        } else {
            ASR::GenericProcedure_t *gp = ASR::down_cast<ASR::GenericProcedure_t>(generic);
            procs = gp->m_procs;
            n_procs = gp->n_procs;
        }
    }

    // A generic spec or a named generic interface of a template can be
    // instantiated when it is an interface block of the template's own
    // procedures. A named generic interface may also extend the generic
    // interface of the same name of the template's host, whose specific
    // procedures it then includes.
    bool is_instantiable_generic_spec(ASR::symbol_t *generic,
            ASR::Template_t *temp) {
        if (!ASR::is_a<ASR::CustomOperator_t>(*generic)
                && !ASR::is_a<ASR::GenericProcedure_t>(*generic)) {
            return false;
        }
        ASR::symbol_t **procs;
        size_t n_procs;
        get_generic_procs(generic, procs, n_procs);
        for (size_t j = 0; j < n_procs; j++) {
            if (ASR::is_a<ASR::GenericProcedure_t>(*generic)
                    && is_template_host_specific(procs[j], temp)) {
                continue;
            }
            if (!ASR::is_a<ASR::Function_t>(*procs[j])
                    || ASRUtils::symbol_parent_symtab(procs[j])
                        != temp->m_symtab) {
                return false;
            }
        }
        return true;
    }

    // A specific procedure declared outside of the template, in a scope that
    // encloses it.
    static bool is_template_host_specific(ASR::symbol_t *proc,
            ASR::Template_t *temp) {
        SymbolTable *parent = ASRUtils::symbol_parent_symtab(proc);
        return parent != temp->m_symtab
            && is_enclosing_scope(parent, temp->m_symtab);
    }

    // The only-list of an INSTANTIATE statement may name a generic spec
    // (operator, assignment or defined input/output) as well as a name. The
    // template must define a generic spec that is named, as an interface
    // block of its own procedures.
    void check_instantiation_generic_specs(const AST::Instantiate_t &x,
            ASR::Template_t *temp) {
        std::string template_name = to_lower(x.m_name);
        for (size_t i = 0; i < x.n_symbols; i++) {
            AST::use_symbol_t *item = x.m_symbols[i];
            std::string remote_sym, local_sym, spec;
            if (!instantiation_generic_spec(item, remote_sym, local_sym, spec)) {
                continue;
            }
            if (AST::is_a<AST::UseWrite_t>(*item)
                    || AST::is_a<AST::UseRead_t>(*item)) {
                if (remote_sym != "~write_formatted"
                        && remote_sym != "~write_unformatted"
                        && remote_sym != "~read_formatted"
                        && remote_sym != "~read_unformatted") {
                    diag.add(diag::Diagnostic(
                        "Can only be `formatted` or `unformatted`",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {item->base.loc})}));
                    throw SemanticAbort();
                }
            }
            ASR::symbol_t *generic = temp->m_symtab->get_symbol(remote_sym);
            if (generic == nullptr) {
                diag.add(diag::Diagnostic(
                    spec + " is not defined in template '" + template_name + "'",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("'" + template_name + "' has no "
                            + spec + " to instantiate", {item->base.loc})}));
                throw SemanticAbort();
            }
            if (!is_instantiable_generic_spec(generic, temp)) {
                diag.add(diag::Diagnostic(
                    "importing " + spec + " from an instantiation of template '"
                    + template_name + "' is not supported yet",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {item->base.loc})}));
                throw SemanticAbort();
            }
        }
    }

    // Instantiate a generic spec of an INSTANTIATE statement, named in its
    // only-list or, without one, any of the template. Its specific procedures
    // are instantiated, reusing the instances already made, and the generic
    // is added to the instantiating scope, extending a generic of the same
    // name already accessible there, including by host association.
    void instantiate_generic_spec(ASR::Template_t *temp,
            const std::string &remote_sym, const std::string &local_sym,
            std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &type_subs,
            std::map<std::string, ASR::symbol_t*> &symbol_subs,
            const Location &loc) {
        ASR::symbol_t *generic = temp->m_symtab->get_symbol(remote_sym);
        ASR::symbol_t **generic_procs;
        size_t n_generic_procs;
        get_generic_procs(generic, generic_procs, n_generic_procs);
        Vec<ASR::symbol_t*> procs;
        procs.reserve(al, n_generic_procs);
        for (size_t i = 0; i < n_generic_procs; i++) {
            ASR::symbol_t *proc = generic_procs[i];
            std::string proc_name = ASRUtils::symbol_name(proc);
            ASR::symbol_t *new_proc;
            if (is_template_host_specific(proc, temp)) {
                // Not instantiated, the same procedure in every instance.
                new_proc = accessible_generic_specific(proc, local_sym, loc);
                if (new_proc == nullptr) {
                    continue;
                }
            } else if (symbol_subs.find(proc_name) != symbol_subs.end()) {
                // A deferred procedure, replaced by its actual argument, or
                // a procedure the only-list also names, already instantiated.
                new_proc = symbol_subs[proc_name];
            } else {
                // Not hiding a host entity, which the generic may extend.
                std::string base_name = "__asr_" + proc_name;
                std::string new_name = base_name;
                for (int k = 1; current_scope->resolve_symbol(new_name); k++) {
                    new_name = base_name + std::to_string(k);
                }
                new_proc = instantiate_symbol(al, current_scope, type_subs,
                    symbol_subs, new_name, proc, diag);
                symbol_subs[proc_name] = new_proc;
            }
            procs.push_back(al, new_proc);
        }
        ASR::asr_t *v;
        if (ASR::is_a<ASR::GenericProcedure_t>(*generic)) {
            ASR::GenericProcedure_t *gp = ASR::down_cast<ASR::GenericProcedure_t>(generic);
            ASR::symbol_t *existing = current_scope->resolve_symbol(local_sym);
            if (existing != nullptr && ASR::is_a<ASR::GenericProcedure_t>(
                    *ASRUtils::symbol_get_past_external(existing))) {
                // Extend the accessible generic interface of the same name
                // with the specific procedures it does not have yet.
                ASR::GenericProcedure_t *existing_gp
                    = ASR::down_cast<ASR::GenericProcedure_t>(
                        ASRUtils::symbol_get_past_external(existing));
                for (size_t i = 0; i < existing_gp->n_procs; i++) {
                    ASR::symbol_t *target = ASRUtils::symbol_get_past_external(
                        existing_gp->m_procs[i]);
                    bool present = false;
                    for (size_t j = 0; j < procs.size() && !present; j++) {
                        present = ASRUtils::symbol_get_past_external(
                            procs[j]) == target;
                    }
                    if (present) {
                        continue;
                    }
                    ASR::symbol_t *s = accessible_generic_specific(
                        existing_gp->m_procs[i], local_sym, loc);
                    if (s != nullptr) {
                        procs.push_back(al, s);
                    }
                }
            }
            v = ASR::make_GenericProcedure_t(al, loc, current_scope,
                s2c(al, local_sym), procs.p, procs.size(), gp->m_access);
        } else {
            append_accessible_custom_operator_procs(
                current_scope->resolve_symbol(local_sym), procs);
            v = ASR::make_CustomOperator_t(al, loc, current_scope,
                s2c(al, local_sym), procs.p, procs.size(),
                ASR::down_cast<ASR::CustomOperator_t>(generic)->m_access);
        }
        current_scope->add_or_overwrite_symbol(local_sym,
            ASR::down_cast<ASR::symbol_t>(v));
    }

    // An instantiated procedure is a new entity, so its local name must differ
    // from the name of the template it instantiates, which is already a local
    // identifier of this scope (F2028 20.3.1 p3). For a templated subprogram
    // this rejects `only: g => g`, `only: g` and an instantiation without an
    // only-list, which all name the instance after the templated subprogram.
    void check_instantiation_local_names(const AST::Instantiate_t &x,
            ASR::Template_t *temp) {
        std::string template_name = to_lower(x.m_name);
        bool is_templated_subprogram = false;
        bool is_subroutine = false;
        ASR::symbol_t *self = temp->m_symtab->get_symbol(temp->m_name);
        if (self && ASR::is_a<ASR::Function_t>(*self)) {
            is_templated_subprogram = true;
            is_subroutine = ASR::down_cast<ASR::Function_t>(self)
                ->m_return_var == nullptr;
        }
        std::string local_name;
        std::string remote_name;
        Location loc = x.base.base.loc;
        if (x.n_symbols == 0) {
            for (auto const &sym_pair: temp->m_symtab->get_scope()) {
                ASR::symbol_t *s = sym_pair.second;
                std::string s_name = ASRUtils::symbol_name(s);
                if (ASR::is_a<ASR::Function_t>(*s)
                        && !ASRUtils::is_template_arg(&temp->base, s_name)
                        && to_lower(s_name) == template_name) {
                    local_name = s_name;
                    remote_name = s_name;
                    break;
                }
            }
        } else {
            for (size_t i = 0; i < x.n_symbols; i++) {
                if (!AST::is_a<AST::UseSymbol_t>(*x.m_symbols[i])) {
                    continue;
                }
                AST::UseSymbol_t *use_symbol =
                    AST::down_cast<AST::UseSymbol_t>(x.m_symbols[i]);
                std::string name = to_lower(use_symbol->m_local_rename
                    ? use_symbol->m_local_rename : use_symbol->m_remote_sym);
                if (name == template_name) {
                    local_name = name;
                    remote_name = to_lower(use_symbol->m_remote_sym);
                    loc = use_symbol->base.base.loc;
                    break;
                }
            }
        }
        if (local_name.empty()) {
            return;
        }
        std::string what = is_templated_subprogram
            ? "the templated procedure" : "the template";
        std::string help = "help: give the instance a different local name,"
            " e.g. `only: " + local_name + "_instance => " + remote_name + "`";
        if (is_templated_subprogram) {
            help += ", or call it inline as `"
                + std::string(is_subroutine ? "call " : "")
                + template_name + "{...}(...)`";
        }
        diag.add(diag::Diagnostic(
            "instantiated procedure '" + local_name + "' has the same name as "
            + what + " '" + template_name + "' it instantiates",
            diag::Level::Error, diag::Stage::Semantic, {
                diag::Label("'" + local_name + "' already names " + what,
                    {loc}),
                diag::Label(help, {loc}, false)}));
        throw SemanticAbort();
    }

    // An instantiation without an only-list adds every procedure, derived
    // type and named generic interface of the template to this scope under
    // its own name, so none of these names may already be a local identifier
    // of the scope, except that a generic interface extends a generic
    // interface of the same name.
    void check_instantiation_name_clashes(const AST::Instantiate_t &x,
            ASR::Template_t *temp) {
        if (x.n_symbols != 0) {
            return;
        }
        std::string template_name = to_lower(x.m_name);
        for (auto const &sym_pair: temp->m_symtab->get_scope()) {
            ASR::symbol_t *s = sym_pair.second;
            std::string s_name = ASRUtils::symbol_name(s);
            bool is_generic = ASR::is_a<ASR::GenericProcedure_t>(*s)
                && is_instantiable_generic_spec(s, temp);
            if (!(ASR::is_a<ASR::Function_t>(*s) || ASR::is_a<ASR::Struct_t>(*s)
                        || is_generic
                        || is_template_named_constant(s, &temp->base))
                    || ASRUtils::is_template_arg(&temp->base, s_name)) {
                continue;
            }
            ASR::symbol_t *existing = current_scope->get_symbol(s_name);
            if (existing == nullptr || (is_generic
                    && ASR::is_a<ASR::GenericProcedure_t>(
                        *ASRUtils::symbol_get_past_external(existing)))) {
                continue;
            }
            diag.add(diag::Diagnostic(
                "the instantiation of template '" + template_name
                + "' defines '" + s_name + "', which is already declared in"
                " this scope",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("'" + s_name + "' is already declared",
                        {x.base.base.loc}),
                    diag::Label("'" + s_name + "' is declared here",
                        {existing->base.loc}, false),
                    diag::Label("help: name the entities to instantiate in an"
                        " only-list and rename this one, e.g. `only: "
                        + s_name + "_instance => " + s_name + "`",
                        {x.base.base.loc}, false)}));
            throw SemanticAbort();
        }
    }

    // Instantiating a derived type of an only-list also instantiates, under a
    // generated name, each type of the template its components use. When the
    // only-list names such a type after the type that uses it, e.g.
    // `only: o => outer, i => inner`, that instance must become the listed
    // local entity `i`, so that `type(i)` and the component of `o` are the
    // same type. The same holds for an abstract interface of the template
    // that a `procedure(iface) ::` entity uses.
    void rename_dependency_instance(const std::string &generic_name,
            const std::string &new_sym_name,
            std::map<std::string, ASR::symbol_t*> &symbol_subs,
            const std::set<ASR::symbol_t*> &listed_instances) {
        auto dep = symbol_subs.find(generic_name);
        if (dep == symbol_subs.end()
                || listed_instances.find(dep->second) != listed_instances.end()
                || current_scope->get_symbol(new_sym_name) != nullptr) {
            return;
        }
        char **dep_name_ptr = nullptr;
        if (ASR::is_a<ASR::Struct_t>(*dep->second)) {
            dep_name_ptr = &ASR::down_cast<ASR::Struct_t>(dep->second)->m_name;
        } else if (ASR::is_a<ASR::Function_t>(*dep->second)
                && ASRUtils::get_FunctionType(dep->second)->m_deftype
                    == ASR::deftypeType::Interface) {
            dep_name_ptr = &ASR::down_cast<ASR::Function_t>(dep->second)->m_name;
        } else {
            return;
        }
        std::string dep_name = *dep_name_ptr;
        if (current_scope->get_symbol(dep_name) != dep->second) {
            return;
        }
        current_scope->erase_symbol(dep_name);
        *dep_name_ptr = s2c(al, new_sym_name);
        current_scope->add_symbol(new_sym_name, dep->second);
    }

    void visit_Instantiate(const AST::Instantiate_t &x) {
        std::string template_name = to_lower(x.m_name);

        // check if the template exists
        ASR::symbol_t *sym0 = ASRUtils::symbol_get_past_external(
            current_scope->resolve_symbol(template_name));
        if (!sym0) {
            diag.add(diag::Diagnostic(
                "Use of an unspecified template '" + template_name + "'",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }

        // check if the symbol is a template
        ASR::symbol_t *sym = ASRUtils::symbol_get_past_external(sym0);
        if (!ASR::is_a<ASR::Template_t>(*sym)) {
            diag.add(diag::Diagnostic(
                "Cannot instantiate a non-template '" + template_name + "'",
                diag::Level::Error, diag::Stage::Semantic, {
                    diag::Label("", {x.base.base.loc})}));
            throw SemanticAbort();
        }

        ASR::Template_t* temp = ASR::down_cast<ASR::Template_t>(sym);
        check_instantiation_generic_specs(x, temp);
        check_instantiation_local_names(x, temp);
        check_instantiation_name_clashes(x, temp);

        // R1630: the arguments may be given by keyword, so match them against
        // the template's deferred-argument list before using them
        Vec<AST::decl_attribute_t*> ordered_args = match_instantiation_args(
            x.m_args, x.n_args, temp->m_args, temp->n_args,
            "Number of template arguments don't match", x.base.base.loc);

        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs;
        std::map<std::string, ASR::symbol_t*> symbol_subs;

        // Bind every deferred type before checking any deferred procedure,
        // whose interface may use a type listed after it (#13325).
        for (size_t i : instantiation_arg_order(temp)) {
            std::string param = temp->m_args[i];
            AST::decl_attribute_t *arg_attr = ordered_args[i];
            ASR::symbol_t *param_sym = temp->m_symtab->get_symbol(param);
            if (AST::is_a<AST::AttrType_t>(*arg_attr)) {
                // Handling types as instantiate's arguments
                Vec<ASR::dimension_t> dims;
                dims.reserve(al, 0);
                ASR::symbol_t *type_declaration;
                ASR::ttype_t *arg_type = determine_type(arg_attr->base.loc, param,
                    arg_attr, false, false, dims, nullptr, type_declaration, current_procedure_abi_type);
                ASR::ttype_t *param_type = ASRUtils::symbol_type(param_sym);
                if (!ASRUtils::is_type_parameter(*param_type)) {
                    diag.add(diag::Diagnostic(
                        "The type " + ASRUtils::type_to_str_fortran_symbol(arg_type, type_declaration) +
                        " cannot be applied to non-type parameter " + param,
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {arg_attr->base.loc})}));
                    throw SemanticAbort();
                }
                ASR::symbol_t *arg_decl = nullptr;
                if (ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(arg_type))) {
                    arg_decl = type_declaration;
                }
                check_instantiation_arg_type(param_type, param, arg_type,
                    arg_decl, x.m_args[i]->base.loc);
                type_subs[param].first = arg_type;
                if (arg_decl) {
                    type_subs[param].second = arg_decl;
                }
            } else if (AST::is_a<AST::AttrName_t>(*arg_attr)) {
                AST::AttrName_t *attr_name = AST::down_cast<AST::AttrName_t>(arg_attr);
                std::string arg = to_lower(attr_name->m_name);
                if (ASR::is_a<ASR::Function_t>(*param_sym)) {
                    // Handling functions passed as instantiate's arguments
                    ASR::Function_t *f = ASR::down_cast<ASR::Function_t>(param_sym);
                    ASR::symbol_t *f_arg0 = resolve_instantiation_procedure(
                        arg, f, type_subs, symbol_subs, arg_attr->base.loc);
                    if (!f_arg0
                            && ASRUtils::IntrinsicElementalFunctionRegistry::is_intrinsic_function(arg)) {
                        // Handling intrinsic function (e.g. min, max) as
                        // instantiate's argument: build a wrapper function that
                        // calls the intrinsic with the restriction's signature.
                        symbol_subs[f->m_name] = make_intrinsic_procedure_wrapper(
                            arg, f, type_subs, current_scope, arg_attr->base.loc);
                    } else {
                        if (!f_arg0) {
                            diag.add(diag::Diagnostic(
                                "The function argument " + arg + " is not found",
                                diag::Level::Error, diag::Stage::Semantic, {
                                    diag::Label("", {arg_attr->base.loc})}));
                            throw SemanticAbort();
                        }
                        ASR::symbol_t *f_arg = ASRUtils::symbol_get_past_external(f_arg0);
                        if (!ASR::is_a<ASR::Function_t>(*f_arg)) {
                            diag.add(diag::Diagnostic(
                                "The argument for " + param + " must be a function",
                                diag::Level::Error, diag::Stage::Semantic, {
                                    diag::Label("", {arg_attr->base.loc})}));
                            throw SemanticAbort();
                        }
                        if (is_forward_instantiation_procedure(f_arg)) {
                            pending_instantiation_restrictions.push_back(
                                {type_subs, f, f_arg0, arg_attr->base.loc,
                                    x.base.base.loc.first});
                            symbol_subs[f->m_name] = f_arg0;
                        } else {
                            check_restriction(type_subs,
                                symbol_subs, f, f_arg0, arg_attr->base.loc, diag,
                                []() { throw SemanticAbort(); });
                        }
                    }
                } else {
                    ASR::ttype_t *param_type = ASRUtils::symbol_type(param_sym);
                    ASR::symbol_t *arg_sym0 = current_scope->resolve_symbol(arg);
                    if (!arg_sym0) {
                        diag.add(diag::Diagnostic(
                            "the instantiation argument '" + arg + "' for '"
                            + param + "' is not declared",
                            diag::Level::Error, diag::Stage::Semantic, {
                                diag::Label("'" + arg + "' is undeclared",
                                    {x.m_args[i]->base.loc})}));
                        throw SemanticAbort();
                    }
                    if (ASRUtils::is_type_parameter(*param_type)) {
                        // Handling types passed as instantiate's arguments
                        ASR::symbol_t *arg_sym = ASRUtils::symbol_get_past_external(arg_sym0);
                        ASR::ttype_t *arg_type = nullptr;
                        if (ASR::is_a<ASR::Struct_t>(*arg_sym)) {
                            arg_type = ASRUtils::make_StructType_t_util(al, arg_attr->base.loc, arg_sym0, true);
                            type_subs[param].second = arg_sym0;
                        } else if (ASR::is_a<ASR::Variable_t>(*arg_sym)
                                && ASRUtils::is_type_parameter(*ASRUtils::symbol_type(arg_sym))) {
                            // A deferred type of an enclosing template, passed on
                            arg_type = ASRUtils::symbol_type(arg_sym);
                        } else {
                            diag.add(diag::Diagnostic(
                                "the instantiation argument '" + arg + "' for the deferred type '"
                                + param + "' is not a type",
                                diag::Level::Error, diag::Stage::Semantic, {
                                    diag::Label("", {x.m_args[i]->base.loc})}));
                            throw SemanticAbort();
                        }
                        check_instantiation_arg_type(param_type, param, arg_type,
                            type_subs[param].second, x.m_args[i]->base.loc);
                        type_subs[param].first = ASRUtils::duplicate_type(al, arg_type);
                    } else {
                        // Handling local variables passed as instantiate's arguments
                        ASR::ttype_t *arg_type = ASRUtils::symbol_type(arg_sym0);
                        if (!ASRUtils::check_equal_type(arg_type, param_type, ASRUtils::get_expr_from_sym(
                            al, arg_sym0), ASRUtils::get_expr_from_sym(al, param_sym))) {
                            diag.add(diag::Diagnostic(
                                "The type of " + arg + " does not match the type of " + param,
                                diag::Level::Error, diag::Stage::Semantic, {
                                    diag::Label("", {arg_attr->base.loc})}));
                            throw SemanticAbort();
                        }
                        symbol_subs[param] = arg_sym0;
                    }
                }
            } else if (AST::is_a<AST::AttrIntrinsicOperator_t>(*arg_attr)) {
                bind_intrinsic_op_arg(
                    AST::down_cast<AST::AttrIntrinsicOperator_t>(arg_attr)->m_op,
                    param, param_sym, type_subs, symbol_subs, current_scope,
                    x.base.base.loc, arg_attr->base.loc);
            } else if (AST::is_a<AST::AttrDefinedOperator_t>(*arg_attr)) {
                bind_defined_operator_arg(
                    *AST::down_cast<AST::AttrDefinedOperator_t>(arg_attr),
                    param, param_sym, type_subs, symbol_subs, current_scope);
            } else if (AST::is_a<AST::AttrExpr_t>(*arg_attr)) {
                // Handling a constant expression passed for a deferred constant
                symbol_subs[param] = make_instantiation_const_arg(
                    *AST::down_cast<AST::AttrExpr_t>(arg_attr), param,
                    param_sym, current_scope);
            } else {
                diag.add(diag::Diagnostic(
                    "Unsupported template argument",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {arg_attr->base.loc})}));
                throw SemanticAbort();
            }
        }

        // The instantiation reports the errors in the constant expressions it
        // evaluates, such as a division by zero.
        size_t n_diagnostics = diag.diagnostics.size();
        std::map<std::string, ASR::symbol_t*> scope_before = current_scope->get_scope();
        if (x.n_symbols == 0) {
            // Named constants first, so that the other entities that use
            // them refer to these instances.
            for (auto const &sym_pair: temp->m_symtab->get_scope()) {
                ASR::symbol_t *s = sym_pair.second;
                if (is_template_named_constant(s, sym)) {
                    std::string s_name = ASRUtils::symbol_name(s);
                    symbol_subs[s_name] = instantiate_symbol(al, current_scope,
                        type_subs, symbol_subs, s_name, s, diag);
                }
            }
            // An abstract interface that a procedure instantiated before it
            // uses is already instantiated, under a generated name; that
            // instance becomes the named one, as for derived types below.
            std::set<ASR::symbol_t*> named_procedures;
            for (auto const &sym_pair: temp->m_symtab->get_scope()) {
                ASR::symbol_t *s = sym_pair.second;
                std::string s_name = ASRUtils::symbol_name(s);
                if (ASR::is_a<ASR::Function_t>(*s) && !ASRUtils::is_template_arg(sym, s_name)) {
                    rename_dependency_instance(s_name, s_name, symbol_subs,
                        named_procedures);
                    named_procedures.insert(instantiate_symbol(al, current_scope,
                        type_subs, symbol_subs, s_name, s, diag));
                }
            }
            // Every derived type of the template is an entity of the
            // instantiation under its own name. A procedure instantiated above
            // may already have instantiated a type it uses under a generated
            // name; that instance becomes the named one, so that the
            // procedure and the users of the type share the same type.
            std::set<ASR::symbol_t*> named_instances;
            for (auto const &sym_pair: temp->m_symtab->get_scope()) {
                ASR::symbol_t *s = sym_pair.second;
                std::string s_name = ASRUtils::symbol_name(s);
                if (ASR::is_a<ASR::Struct_t>(*s) && !ASRUtils::is_template_arg(sym, s_name)) {
                    rename_dependency_instance(s_name, s_name, symbol_subs,
                        named_instances);
                    named_instances.insert(instantiate_symbol(al, current_scope,
                        type_subs, symbol_subs, s_name, s, diag));
                }
            }
            // Generic specs last, so that they reuse the instances of their
            // specific procedures.
            for (auto const &sym_pair: temp->m_symtab->get_scope()) {
                if (is_instantiable_generic_spec(sym_pair.second, temp)) {
                    instantiate_generic_spec(temp, sym_pair.first,
                        sym_pair.first, type_subs, symbol_subs,
                        x.base.base.loc);
                }
            }
        } else {
            std::set<ASR::symbol_t*> listed_instances;
            for (size_t i = 0; i < x.n_symbols; i++){
                if (!AST::is_a<AST::UseSymbol_t>(*x.m_symbols[i])) {
                    continue;
                }
                AST::UseSymbol_t* use_symbol = AST::down_cast<AST::UseSymbol_t>(x.m_symbols[i]);
                std::string generic_name = to_lower(use_symbol->m_remote_sym);
                ASR::symbol_t *s = temp->m_symtab->get_symbol(generic_name);
                if (s == nullptr) {
                    diag.add(diag::Diagnostic(
                        "Symbol " + generic_name + " was not found",
                        diag::Level::Error, diag::Stage::Semantic, {
                            diag::Label("", {x.base.base.loc})}));
                    throw SemanticAbort();
                }
                std::string new_sym_name = generic_name;
                if (use_symbol->m_local_rename) {
                    new_sym_name = to_lower(use_symbol->m_local_rename);
                }
                rename_dependency_instance(generic_name, new_sym_name,
                    symbol_subs, listed_instances);
                ASR::symbol_t* new_sym = instantiate_symbol(al, current_scope, type_subs, symbol_subs, new_sym_name, s,
                    diag);
                symbol_subs[generic_name] = new_sym;
                listed_instances.insert(new_sym);
            }
            // Generic specs last, so that they reuse the instances of their
            // specific procedures that the only-list names.
            for (size_t i = 0; i < x.n_symbols; i++) {
                std::string remote_sym, local_sym, spec;
                if (instantiation_generic_spec(x.m_symbols[i], remote_sym,
                        local_sym, spec)) {
                    instantiate_generic_spec(temp, remote_sym, local_sym,
                        type_subs, symbol_subs, x.m_symbols[i]->base.loc);
                }
            }
        }

        if (diag.diagnostics.size() > n_diagnostics) {
            erase_failed_instantiation(current_scope, scope_before);
            throw SemanticAbort();
        }

        if (scoping_unit_kind == ScopingUnitKind::Module
                || scoping_unit_kind == ScopingUnitKind::Submodule) {
            for (auto const &item : current_scope->get_scope()) {
                if (scope_before.find(item.first) == scope_before.end()) {
                    module_instantiated_symbols.push_back(item.first);
                }
            }
        }

        instantiate_types[x.base.base.loc.first] = type_subs;
        instantiate_symbols[x.base.base.loc.first] = symbol_subs;
    }

    // TODO: give proper location to each symbol
    ASR::symbol_t* replace_symbol(ASR::symbol_t* s, std::string name) {
        switch (s->type) {
            case ASR::symbolType::Variable: {
                ASR::Variable_t* v = ASR::down_cast<ASR::Variable_t>(s);
                ASR::ttype_t* t = ASRUtils::duplicate_type(al, v->m_type);
                ASR::dimension_t* tp_m_dims = nullptr;
                size_t tp_n_dims = ASRUtils::extract_dimensions_from_ttype(t, tp_m_dims);
                t = ASRUtils::type_get_past_array(t);
                if (ASR::is_a<ASR::TypeParameter_t>(*t)) {
                    ASR::TypeParameter_t* tp = ASR::down_cast<ASR::TypeParameter_t>(t);
                    context_map[tp->m_param] = name;
                    if (name.compare("integer") == 0) {
                        t = ASRUtils::TYPE(ASR::make_Integer_t(al,
                            tp->base.base.loc, compiler_options.po.default_integer_kind));
                    } else {
                        t = ASRUtils::TYPE(ASR::make_TypeParameter_t(al,
                            tp->base.base.loc, s2c(al, name),
                            tp->m_deferred_attr, tp->m_is_class));
                    }
                    t = ASRUtils::make_Array_t_util(al, tp->base.base.loc,
                        t, tp_m_dims, tp_n_dims);
                }
                ASR::asr_t* new_v = ASRUtils::make_Variable_t_util(al, v->base.base.loc,
                    current_scope, s2c(al, name), v->m_dependencies,
                    v->n_dependencies, v->m_intent,
                    v->m_symbolic_value, v->m_value, v->m_storage, t,
                    v->m_type_declaration, v->m_abi, v->m_access,
                    v->m_presence, v->m_value_attr);
                return ASR::down_cast<ASR::symbol_t>(new_v);
            }
            case ASR::symbolType::Function: {
                ASR::Function_t* f = ASR::down_cast<ASR::Function_t>(s);
                ASR::FunctionType_t* ftype = ASR::down_cast<ASR::FunctionType_t>(
                    f->m_function_signature);
                SymbolTable* new_scope = al.make_new<SymbolTable>(current_scope);

                Vec<ASR::expr_t*> args;
                args.reserve(al, f->n_args);
                for (size_t i=0; i<f->n_args; i++) {
                    ASR::Variable_t* param_var = ASR::down_cast<ASR::Variable_t>(
                        (ASR::down_cast<ASR::Var_t>(f->m_args[i]))->m_v);
                    ASR::ttype_t* param_type = ASRUtils::expr_type(f->m_args[i]);
                    ASR::dimension_t* tp_m_dims = nullptr;
                    size_t tp_n_dims = ASRUtils::extract_dimensions_from_ttype(param_type, tp_m_dims);
                    param_type = ASRUtils::type_get_past_array(param_type);
                    if (ASR::is_a<ASR::TypeParameter_t>(*param_type)) {
                        ASR::TypeParameter_t* tp = ASR::down_cast<ASR::TypeParameter_t>(param_type);
                        if (context_map.find(tp->m_param) != context_map.end()) {
                            std::string pt = context_map[tp->m_param];
                            if (pt.compare("integer") == 0) {
                                param_type = ASRUtils::TYPE(ASR::make_Integer_t(al,
                                    tp->base.base.loc, compiler_options.po.default_integer_kind));
                            } else {
                                param_type = ASRUtils::TYPE(ASR::make_TypeParameter_t(
                                    al, tp->base.base.loc, s2c(al, context_map[tp->m_param]),
                                    tp->m_deferred_attr, tp->m_is_class));
                            }
                            if( tp_n_dims > 0 ) {
                                param_type = ASRUtils::make_Array_t_util(al, tp->base.base.loc,
                                    param_type, tp_m_dims, tp_n_dims);
                            }
                        }
                    }

                    Location loc = param_var->base.base.loc;
                    std::string var_name = param_var->m_name;
                    ASR::intentType s_intent = param_var->m_intent;
                    ASR::expr_t *init_expr = nullptr;
                    ASR::expr_t *value = nullptr;
                    ASR::storage_typeType storage_type = param_var->m_storage;
                    ASR::abiType abi_type = param_var->m_abi;
                    ASR::symbol_t *type_decl = nullptr;
                    ASR::accessType s_access = param_var->m_access;
                    ASR::presenceType s_presence = param_var->m_presence;
                    bool value_attr = param_var->m_value_attr;

                    SetChar variable_dependencies_vec;
                    variable_dependencies_vec.reserve(al, 1);
                    ASRUtils::collect_variable_dependencies(al, variable_dependencies_vec, param_type);
                    ASR::asr_t *v = ASRUtils::make_Variable_t_util(al, loc, new_scope,
                        s2c(al, var_name), variable_dependencies_vec.p,
                        variable_dependencies_vec.size(),
                        s_intent, init_expr, value, storage_type, param_type,
                        type_decl, abi_type, s_access, s_presence, value_attr);

                    new_scope->add_symbol(var_name, ASR::down_cast<ASR::symbol_t>(v));
                    ASR::symbol_t* var = new_scope->get_symbol(var_name);
                    args.push_back(al, ASRUtils::EXPR(ASR::make_Var_t(al, f->base.base.loc, var)));
                }

                ASR::expr_t *new_return_var_ref = nullptr;
                if (f->m_return_var != nullptr) {
                    ASR::Variable_t *return_var = ASR::down_cast<ASR::Variable_t>(
                        (ASR::down_cast<ASR::Var_t>(f->m_return_var))->m_v);
                    std::string return_var_name = return_var->m_name;
                    ASR::ttype_t *return_type = ASRUtils::expr_type(f->m_return_var);
                    ASR::dimension_t* tp_m_dims = nullptr;
                    size_t tp_n_dims = ASRUtils::extract_dimensions_from_ttype(return_type, tp_m_dims);
                    return_type = ASRUtils::type_get_past_array(return_type);
                    if (ASR::is_a<ASR::TypeParameter_t>(*return_type)) {
                        ASR::TypeParameter_t* tp = ASR::down_cast<ASR::TypeParameter_t>(return_type);
                        if (context_map.find(tp->m_param) != context_map.end()) {
                            std::string pt = context_map[tp->m_param];
                            if (pt.compare("integer") == 0) {
                                return_type = ASRUtils::TYPE(ASR::make_Integer_t(al,
                                    tp->base.base.loc, compiler_options.po.default_integer_kind));
                            } else {
                                return_type = ASRUtils::TYPE(ASR::make_TypeParameter_t(
                                    al, tp->base.base.loc, s2c(al, context_map[tp->m_param]),
                                    tp->m_deferred_attr, tp->m_is_class));
                            }
                            if( tp_n_dims > 0 ) {
                                return_type = ASRUtils::make_Array_t_util(al, tp->base.base.loc,
                                    return_type, tp_m_dims, tp_n_dims);
                            }
                        }
                    }
                    SetChar variable_dependencies_vec;
                    variable_dependencies_vec.reserve(al, 1);
                    ASRUtils::collect_variable_dependencies(al, variable_dependencies_vec, return_type);
                    ASR::asr_t *new_return_var = ASRUtils::make_Variable_t_util(al, return_var->base.base.loc,
                        new_scope, s2c(al, return_var_name),
                        variable_dependencies_vec.p,
                        variable_dependencies_vec.size(),
                        return_var->m_intent, nullptr, nullptr,
                        return_var->m_storage, return_type,
                        return_var->m_type_declaration, return_var->m_abi,
                        return_var->m_access, return_var->m_presence,
                        return_var->m_value_attr);
                    new_scope->add_symbol(return_var_name, ASR::down_cast<ASR::symbol_t>(new_return_var));
                    new_return_var_ref = ASRUtils::EXPR(ASR::make_Var_t(al, f->base.base.loc,
                        new_scope->get_symbol(return_var_name)));
                }

                ASR::asr_t* new_f = ASRUtils::make_Function_t_util(al, f->base.base.loc,
                    new_scope, s2c(al, name), f->m_dependencies, f->n_dependencies, args.p,
                    args.size(), nullptr, 0, new_return_var_ref, ftype->m_abi, f->m_access,
                    ftype->m_deftype, ftype->m_bindc_name, ftype->m_elemental, ftype->m_pure,
                    ftype->m_module, ftype->m_inline, ftype->m_static,
                    ftype->m_restrictions, ftype->n_restrictions,
                    ftype->m_is_restriction, f->m_deterministic, f->m_side_effect_free);
                return ASR::down_cast<ASR::symbol_t>(new_f);
            }
            default : {
                std::string sym_name = ASRUtils::symbol_name(s);
                diag.add(diag::Diagnostic(
                    "Symbol not found " + sym_name,
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {s->base.loc})}));
                throw SemanticAbort();
            }
        }
    }

    void visit_Enum(const AST::Enum_t &x) {
        IgnoreTkrScope ignore_tkr_scope(*this, false);
        visit_EnumUtil(x);
    }

};

Result<ASR::asr_t*> symbol_table_visitor(Allocator &al, AST::TranslationUnit_t &ast,
        diag::Diagnostics &diagnostics,
        SymbolTable *symbol_table, CompilerOptions &compiler_options,
        std::map<uint64_t, std::map<std::string, ASR::ttype_t*>>& implicit_mapping,
        std::map<uint64_t, std::vector<std::string>>& external_procedures_mapping,
        std::map<uint32_t, std::set<std::string>> &procedure_references,
        std::map<uint64_t, std::vector<std::string>>& explicit_intrinsic_procedures_mapping,
        std::map<uint32_t, std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>>> &instantiate_types,
        std::map<uint32_t, std::map<std::string, ASR::symbol_t*>> &instantiate_symbols,
        std::map<std::string, std::map<std::string, std::vector<AST::decl_stmt_t*>>> &entry_functions,
        std::map<std::string, std::vector<int>> &entry_function_arguments_mapping,
        std::map<uint32_t, std::vector<ASR::stmt_t*>> &data_structure,
        GenericInstanceCompletions &generic_instance_completions,
        std::set<ASR::symbol_t*> &getter_functions, LCompilers::LocationManager &lm,
        const std::map<std::string, ASR::ttype_t*> *interactive_implicit_types)
{
    SymbolTableVisitor v(al, symbol_table, diagnostics, compiler_options,
                         implicit_mapping, external_procedures_mapping, procedure_references,
                         explicit_intrinsic_procedures_mapping,
                         instantiate_types, instantiate_symbols, entry_functions,
                         entry_function_arguments_mapping, data_structure,
                         generic_instance_completions, getter_functions, lm);
    if (interactive_implicit_types) {
        v.implicit_dictionary = *interactive_implicit_types;
    }
    try {
        v.visit_TranslationUnit(ast);
    } catch (const SemanticAbort &) {
        Error error;
        return error;
    }
    ASR::asr_t *unit = v.tmp;
    return unit;
}

BlockInterfaceVisitor::BlockInterfaceVisitor(Allocator &al, SymbolTable *block_scope,
        diag::Diagnostics &diagnostics, CompilerOptions &compiler_options,
        std::map<uint64_t, std::map<std::string, ASR::ttype_t*>> &implicit_mapping,
        std::map<uint64_t, std::vector<std::string>> &external_procedures_mapping,
        std::map<uint32_t, std::set<std::string>> &procedure_references,
        std::map<uint64_t, std::vector<std::string>> &explicit_intrinsic_procedures_mapping,
        std::map<uint32_t, std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>>> &instantiate_types,
        std::map<uint32_t, std::map<std::string, ASR::symbol_t*>> &instantiate_symbols,
        std::map<std::string, std::map<std::string, std::vector<AST::decl_stmt_t*>>> &entry_functions,
        std::map<std::string, std::vector<int>> &entry_function_arguments_mapping,
        std::map<uint32_t, std::vector<ASR::stmt_t*>> &data_structure,
        GenericInstanceCompletions &generic_instance_completions,
        std::set<ASR::symbol_t*> &getter_functions,
        LCompilers::LocationManager &lm)
    : v(std::make_unique<SymbolTableVisitor>(al, block_scope, diagnostics,
        compiler_options, implicit_mapping, external_procedures_mapping, procedure_references,
        explicit_intrinsic_procedures_mapping, instantiate_types,
        instantiate_symbols, entry_functions, entry_function_arguments_mapping,
        data_structure, generic_instance_completions, getter_functions, lm))
{
    v->global_scope = block_scope;
    while (v->global_scope->parent != nullptr) {
        v->global_scope = v->global_scope->parent;
    }
}

BlockInterfaceVisitor::~BlockInterfaceVisitor() = default;

void BlockInterfaceVisitor::visit_Interface(const AST::Interface_t &x)
{
    v->visit_Interface(x);
}

void BlockInterfaceVisitor::finalize(Allocator &al, SetChar &module_dependencies,
        std::vector<std::pair<ASR::symbol_t*, ASR::symbol_t*>> &construct_variable_pointers)
{
    v->finalize_interfaces();
    v->report_saved_without_declaration();
    for (size_t i = 0; i < v->current_module_dependencies.size(); i++) {
        module_dependencies.push_back(al, v->current_module_dependencies[i]);
    }
    construct_variable_pointers.insert(construct_variable_pointers.end(),
        v->construct_variable_pointers.begin(), v->construct_variable_pointers.end());
}

} // namespace LCompilers::LFortran
