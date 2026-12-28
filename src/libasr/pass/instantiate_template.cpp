#include <cmath>
#include <set>

#include <libasr/asr_utils.h>
#include <libasr/asr_side_effect.h>
#include <libasr/asr.h>
#include <libasr/pass/pass_utils.h>
#include <libasr/pass/intrinsic_function_registry.h>
#include <libasr/pass/intrinsic_array_function_registry.h>
#include <libasr/semantic_exception.h>

namespace LCompilers {

// An instantiation for a type that owns runtime trait components can have
// dynamic lifecycle effects that its generic definition does not have.
static void retain_trait_lifecycle_effects(ASR::Function_t &function) {
    if (ASR::has_trait_lifecycle_effects(function)) {
        function.m_side_effect_free = false;
        function.m_deterministic = false;
    }
}

// Returns true if any argument or the return type of an intrinsic carries
// an unsubstituted TypeParameter_t.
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

// Rebuilds a formerly type-set-polymorphic IntrinsicElementalFunction once all
// TypeParameter_t arguments and return types have been substituted with concrete
// types, so inquiry intrinsics (huge, tiny, epsilon, kind, radix, digits, ...)
// fold into TypeInquiry constants and overload_id/return_type/m_value are exact.
static ASR::asr_t* rebuild_concrete_intrinsic_elemental(
        Allocator &al, ASR::IntrinsicElementalFunction_t *orig,
        Vec<ASR::expr_t*> &args, ASR::ttype_t *type) {
    if (!intrinsic_has_type_parameter(orig->m_args, orig->n_args, orig->m_type) ||
            intrinsic_has_type_parameter(args.p, args.size(), type)) {
        return nullptr;
    }
    const Location &loc = orig->base.base.loc;
    using IEF = ASRUtils::IntrinsicElementalFunctions;
    auto id = static_cast<IEF>(orig->m_intrinsic_id);
    Vec<ASR::expr_t*> create_args;
    if (args.size() == 1 && (id == IEF::Real || id == IEF::Int ||
            id == IEF::Nint || id == IEF::Floor || id == IEF::Ceiling ||
            id == IEF::Aint || id == IEF::Anint)) {
        create_args.reserve(al, 2);
        create_args.push_back(al, args[0]);
        int kind = ASRUtils::extract_kind_from_ttype_t(type);
        ASR::ttype_t *int4_type = ASRUtils::TYPE(ASR::make_Integer_t(al, loc, 4));
        create_args.push_back(al, ASRUtils::EXPR(
            ASR::make_IntegerConstant_t(al, loc, kind, int4_type)));
    } else {
        create_args.from_pointer_n_copy(al, args.p, args.size());
    }
    ASRUtils::create_intrinsic_function create_func =
        ASRUtils::IntrinsicElementalFunctionRegistry::get_create_function(
            orig->m_intrinsic_id);
    if (!create_func) return nullptr;
    diag::Diagnostics create_diag;
    ASR::asr_t *rebuilt = create_func(al, loc, create_args, create_diag);
    if (rebuilt && !create_diag.has_error()) {
        return rebuilt;
    }
    return nullptr;
}

// The descriptor dummy of an erased entry for its trait parameter `binder`.
static std::string trait_descriptor_dummy_name(const std::string &binder) {
    return "__descriptor_" + binder;
}

// class(P) of a trait parameter P bound in `types`: a trait object of the
// bound trait's contract, imported into `scope`, or class(Q) of the caller's
// trait parameter Q that P is forwarded to. Any other type is unchanged.
static ASR::ttype_t *substitute_trait_parameter_object(Allocator &al, ASR::ttype_t *type,
        const std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &types,
        SymbolTable *scope) {
    if (!type || !ASR::is_a<ASR::TraitObjectType_t>(*type)) return type;
    ASR::symbol_t *binder = ASRUtils::trait_object_binder(type);
    if (!binder) return type;
    auto bound = types.find(ASRUtils::symbol_name(binder));
    if (bound == types.end() || !bound->second.first) return type;
    if (ASR::is_a<ASR::TraitDescriptorType_t>(*bound->second.first)) {
        // An erased entry: a trait object of the trait whose descriptor the
        // entry's dummy for P is (E10).
        ASR::symbol_t *dummy = scope->resolve_symbol(trait_descriptor_dummy_name(
            ASR::down_cast<ASR::TraitDescriptorType_t>(bound->second.first)->m_parameter));
        LCOMPILERS_ASSERT(dummy && ASRUtils::trait_descriptor_variable(dummy));
        return ASRUtils::TYPE(ASR::make_TraitObjectType_t(al, type->base.loc, dummy));
    }
    if (ASR::is_a<ASR::TraitObjectType_t>(*bound->second.first)) {
        return ASRUtils::import_trait_type(al, ASRUtils::duplicate_type(al,
            bound->second.first), scope);
    }
    if (ASR::is_a<ASR::TypeParameter_t>(*bound->second.first) && bound->second.second) {
        return ASRUtils::TYPE(ASR::make_TraitObjectType_t(al, type->base.loc,
            bound->second.second));
    }
    return type;
}

// The contract that a conformance query of the trait parameter `contract`
// names once its binder is bound in `types`: the bound trait's contract,
// imported into `scope`, or the binder it is forwarded to. Any other
// contract is unchanged.
static ASR::symbol_t *substitute_trait_parameter_contract(Allocator &al,
        ASR::symbol_t *contract,
        const std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &types,
        SymbolTable *scope) {
    if (!ASRUtils::trait_parameter_binder(contract)) return contract;
    auto *type = substitute_trait_parameter_object(al, ASRUtils::TYPE(
        ASR::make_TraitObjectType_t(al, contract->base.loc, contract)), types, scope);
    return ASR::down_cast<ASR::TraitObjectType_t>(type)->m_contract;
}

namespace LPython {

class SymbolRenamer : public ASR::BaseExprStmtDuplicator<SymbolRenamer>
{
public:
    SymbolTable* current_scope;
    std::map<std::string, ASR::ttype_t*> &type_subs;
    std::string new_sym_name;

    SymbolRenamer(Allocator& al, std::map<std::string, ASR::ttype_t*>& type_subs,
            SymbolTable* current_scope, std::string new_sym_name):
        BaseExprStmtDuplicator(al),
        current_scope{current_scope},
        type_subs{type_subs},
        new_sym_name{new_sym_name}
        {}

    ASR::symbol_t* rename_symbol(ASR::symbol_t *x) {
        switch (x->type) {
            case (ASR::symbolType::Variable): {
                ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(x);
                return rename_Variable(v);
            }
            case (ASR::symbolType::Function): {
                if (current_scope->get_symbol(new_sym_name)) {
                    return current_scope->get_symbol(new_sym_name);
                }
                ASR::Function_t *f = ASR::down_cast<ASR::Function_t>(x);
                return rename_Function(f);
            }
            default: {
                std::string sym_name = ASRUtils::symbol_name(x);
                throw new LCompilersException("Symbol renaming not supported "
                    " for " + sym_name);
            }
        }
    }

    ASR::symbol_t* rename_Variable(ASR::Variable_t *x) {
        ASR::ttype_t *t = x->m_type;
        ASR::dimension_t* tp_m_dims = nullptr;
        int tp_n_dims = checked_integer_cast<int>(ASRUtils::extract_dimensions_from_ttype(t, tp_m_dims));

        if (ASR::is_a<ASR::TypeParameter_t>(*t)) {
            ASR::TypeParameter_t *tp = ASR::down_cast<ASR::TypeParameter_t>(t);
            if (type_subs.find(tp->m_param) != type_subs.end()) {
                t = ASRUtils::make_Array_t_util(al, tp->base.base.loc,
                    ASRUtils::duplicate_type(al, type_subs[tp->m_param]),
                    tp_m_dims, tp_n_dims);
            } else {
                t = ASRUtils::make_Array_t_util(al, tp->base.base.loc, ASRUtils::TYPE(
                    ASR::make_TypeParameter_t(al, tp->base.base.loc,
                    s2c(al, new_sym_name), tp->m_deferred_attr,
                    tp->m_is_class)), tp_m_dims, tp_n_dims);
                type_subs[tp->m_param] = t;
            }
        }

        if (current_scope->get_symbol(new_sym_name)) {
            return current_scope->get_symbol(new_sym_name);
        }

        ASR::symbol_t* new_v = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(
            al, x->base.base.loc,
            current_scope, s2c(al, new_sym_name), x->m_dependencies,
            x->n_dependencies, x->m_intent, x->m_symbolic_value,
            x->m_value, x->m_storage, t, x->m_type_declaration,
            x->m_abi, x->m_access, x->m_presence, x->m_value_attr,
            x->m_target_attr, x->m_contiguous_attr, x->m_bindc_name,
            x->m_is_volatile, x->m_is_asynchronous, x->m_is_protected,
            x->m_pass_attr, x->m_self_argument, x->m_codims, x->n_codims,
            nullptr, ASRUtils::duplicate_ignore_tkr(al, x->m_ignore_tkr)));

        current_scope->add_symbol(new_sym_name, new_v);

        return new_v;
    }

    ASR::symbol_t* rename_Function(ASR::Function_t *x) {
        ASR::FunctionType_t* ftype = ASR::down_cast<ASR::FunctionType_t>(x->m_function_signature);

        SymbolTable* parent_scope = current_scope;
        current_scope = al.make_new<SymbolTable>(parent_scope);

        Vec<ASR::expr_t*> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            ASR::expr_t *new_arg = duplicate_expr(x->m_args[i]);
            args.push_back(al, new_arg);
        }

        ASR::expr_t *new_return_var_ref = nullptr;
        if (x->m_return_var != nullptr) {
            new_return_var_ref = duplicate_expr(x->m_return_var);
        }

        ASR::symbol_t *new_f = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Function_t_util(
            al, x->base.base.loc, current_scope, s2c(al, new_sym_name), x->m_dependencies,
            x->n_dependencies, args.p, args.size(), nullptr, 0, new_return_var_ref, ftype->m_abi,
            x->m_access, ftype->m_deftype, ftype->m_bindc_name, ftype->m_elemental,
            ftype->m_pure, ftype->m_module, ftype->m_inline, ftype->m_static, ftype->m_restrictions,
            ftype->n_restrictions, ftype->m_is_restriction, x->m_deterministic, x->m_side_effect_free));

        parent_scope->add_symbol(new_sym_name, new_f);
        current_scope = parent_scope;

        return new_f;
    }

    ASR::asr_t* duplicate_Var(ASR::Var_t *x) {
        std::string sym_name = ASRUtils::symbol_name(x->m_v);
        ASR::symbol_t* sym = duplicate_symbol(x->m_v);
        return ASR::make_Var_t(al, x->base.base.loc, sym);
    }

    ASR::symbol_t* duplicate_symbol(ASR::symbol_t *x) {
        ASR::symbol_t* new_symbol = nullptr;
        switch (x->type) {
            case ASR::symbolType::Variable: {
                new_symbol = duplicate_Variable(ASR::down_cast<ASR::Variable_t>(x));
                break;
            }
            default: {
                throw LCompilersException("Unsupported symbol for symbol renaming");
            }
        }
        return new_symbol;
    }

    ASR::symbol_t* duplicate_Variable(ASR::Variable_t *x) {
        ASR::ttype_t *t = x->m_type;

        if (ASR::is_a<ASR::TypeParameter_t>(*t)) {
            ASR::TypeParameter_t *tp = ASR::down_cast<ASR::TypeParameter_t>(t);
            LCOMPILERS_ASSERT(type_subs.find(tp->m_param) != type_subs.end());
            t = ASRUtils::duplicate_type(al, type_subs[tp->m_param]);
        }

        ASR::symbol_t* new_v = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(
            al, x->base.base.loc, current_scope, x->m_name, x->m_dependencies,
            x->n_dependencies, x->m_intent, x->m_symbolic_value,
            x->m_value, x->m_storage, t, x->m_type_declaration,
            x->m_abi, x->m_access, x->m_presence, x->m_value_attr,
            x->m_target_attr, x->m_contiguous_attr, x->m_bindc_name,
            x->m_is_volatile, x->m_is_asynchronous, x->m_is_protected,
            x->m_pass_attr, x->m_self_argument, x->m_codims, x->n_codims,
            nullptr, ASRUtils::duplicate_ignore_tkr(al, x->m_ignore_tkr)));

        current_scope->add_symbol(x->m_name, new_v);

        return new_v;
    }

};

class SymbolInstantiator : public ASR::BaseExprStmtDuplicator<SymbolInstantiator>
{
public:
    SymbolTable *func_scope;            // the instantiate scope
    SymbolTable *current_scope;         // the new function scope
    SymbolTable *template_scope;        // the template scope, where the environment is
    std::map<std::string, std::string>& context_map;
    std::map<std::string, ASR::ttype_t*> type_subs;
    std::map<std::string, ASR::symbol_t*> symbol_subs;
    std::string new_sym_name;
    SetChar dependencies;

    SymbolInstantiator(Allocator &al, std::map<std::string, std::string>& context_map,
            std::map<std::string, ASR::ttype_t*> type_subs,
            std::map<std::string, ASR::symbol_t*> symbol_subs, SymbolTable *func_scope,
            SymbolTable *template_scope, std::string new_sym_name):
        BaseExprStmtDuplicator(al),
        func_scope{func_scope},
        template_scope{template_scope},
        context_map{context_map},
        type_subs{type_subs},
        symbol_subs{symbol_subs},
        new_sym_name{new_sym_name}
        {}

    ASR::symbol_t* instantiate_symbol(ASR::symbol_t *x) {
        switch (x->type) {
            case (ASR::symbolType::Function) : {
                ASR::Function_t *f = ASR::down_cast<ASR::Function_t>(x);
                return instantiate_Function(f);
            }
            case (ASR::symbolType::Struct) : {
                ASR::Struct_t *s = ASR::down_cast<ASR::Struct_t>(x);
                return instantiate_Struct(s);
            }
            default : {
                std::string sym_name = ASRUtils::symbol_name(x);
                throw new LCompilersException("Instantiation of " + sym_name
                    + " symbol is not supported");
            };
        }
    }

    ASR::symbol_t* instantiate_body(ASR::Function_t *new_f, ASR::Function_t *f) {
        current_scope = new_f->m_symtab;

        for (auto const &sym_pair: f->m_symtab->get_scope()) {
            if (new_f->m_symtab->resolve_symbol(sym_pair.first) == nullptr) {
                ASR::symbol_t *sym = sym_pair.second;
                if (ASR::is_a<ASR::ExternalSymbol_t>(*sym)) {
                    ASR::ExternalSymbol_t *ext_sym = ASR::down_cast<ASR::ExternalSymbol_t>(sym);
                    std::string m_name = ext_sym->m_module_name;
                    if (context_map.find(m_name) != context_map.end()) {
                        std::string new_m_name = context_map[m_name];
                        std::string member_name = ext_sym->m_original_name;
                        std::string new_x_name = "1_" + new_m_name + "_" + member_name;

                        ASR::symbol_t* new_x = current_scope->get_symbol(new_x_name);
                        if (new_x) { return new_x; }

                        ASR::symbol_t* new_sym = current_scope->resolve_symbol(new_m_name);
                        ASR::symbol_t* member_sym = ASRUtils::symbol_symtab(new_sym)->resolve_symbol(member_name);

                        new_x = ASR::down_cast<ASR::symbol_t>(ASR::make_ExternalSymbol_t(
                            al, ext_sym->base.base.loc, current_scope, s2c(al, new_x_name), member_sym,
                        s2c(al, new_m_name), nullptr, 0, s2c(al, member_name), ext_sym->m_access));
                        current_scope->add_symbol(new_x_name, new_x);
                        context_map[ext_sym->m_name] = new_x_name;
                    } else {
                        ASRUtils::SymbolDuplicator dupl(al);
                        dupl.duplicate_symbol(sym, current_scope);
                    }
                }
            }
        }

        Vec<ASR::stmt_t*> body;
        body.reserve(al, f->n_body);
        for (size_t i=0; i<f->n_body; i++) {
            ASR::stmt_t *new_body = this->duplicate_stmt(f->m_body[i]);
            if (new_body != nullptr) {
                body.push_back(al, new_body);
            }
        }

        SetChar deps_vec;
        deps_vec.reserve(al, new_f->n_dependencies + dependencies.size());
        for (size_t i=0; i<new_f->n_dependencies; i++) {
            char* dep = new_f->m_dependencies[i];
            deps_vec.push_back(al, dep);
        }
        for (size_t i=0; i<dependencies.size(); i++) {
            char* dep = dependencies[i];
            deps_vec.push_back(al, dep);
        }

        new_f->m_body = body.p;
        new_f->n_body = body.size();
        new_f->m_dependencies = deps_vec.p;
        new_f->n_dependencies = deps_vec.size();
        retain_trait_lifecycle_effects(*new_f);

        ASR::symbol_t *t = current_scope->resolve_symbol(new_sym_name);
        return t;
    }

    ASR::symbol_t* instantiate_Function(ASR::Function_t *x) {
        dependencies.clear(al);
        current_scope = al.make_new<SymbolTable>(func_scope);

        Vec<ASR::expr_t*> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            ASR::expr_t *new_arg = duplicate_expr(x->m_args[i]);
            args.push_back(al, new_arg);
        }

        ASR::expr_t *new_return_var_ref = nullptr;
        if (x->m_return_var != nullptr) {
            new_return_var_ref = duplicate_expr(x->m_return_var);
        }

        // Rebuild the symbol table
        for (auto const &sym_pair: x->m_symtab->get_scope()) {
            duplicate_symbol(sym_pair.second);
        }

        ASR::abiType func_abi = ASRUtils::get_FunctionType(x)->m_abi;
        ASR::accessType func_access = x->m_access;
        ASR::deftypeType func_deftype = ASRUtils::get_FunctionType(x)->m_deftype;
        char *bindc_name = ASRUtils::get_FunctionType(x)->m_bindc_name;

        bool func_elemental =  ASRUtils::get_FunctionType(x)->m_elemental;
        bool func_pure = ASRUtils::get_FunctionType(x)->m_pure;
        bool func_module = ASRUtils::get_FunctionType(x)->m_module;

        SetChar deps_vec;
        deps_vec.reserve(al, dependencies.size());
        for( size_t i = 0; i < dependencies.size(); i++ ) {
            char* dep = dependencies[i];
            deps_vec.push_back(al, dep);
        }

        ASR::asr_t *result = ASRUtils::make_Function_t_util(
            al, x->base.base.loc,
            current_scope, s2c(al, new_sym_name),
            deps_vec.p, deps_vec.size(),
            args.p, args.size(),
            nullptr, 0,
            new_return_var_ref,
            func_abi, func_access, func_deftype, bindc_name,
            func_elemental, func_pure, func_module, ASRUtils::get_FunctionType(x)->m_inline,
            ASRUtils::get_FunctionType(x)->m_static, ASRUtils::get_FunctionType(x)->m_restrictions,
            ASRUtils::get_FunctionType(x)->n_restrictions, false,
            x->m_deterministic, x->m_side_effect_free);

        ASR::symbol_t *t = ASR::down_cast<ASR::symbol_t>(result);
        func_scope->add_symbol(new_sym_name, t);
        context_map[x->m_name] = new_sym_name;

        return t;
    }

    ASR::symbol_t* instantiate_Struct(ASR::Struct_t *x) {
        current_scope = al.make_new<SymbolTable>(func_scope);
        for (auto const &sym_pair: x->m_symtab->get_scope()) {
            if (ASR::is_a<ASR::Variable_t>(*sym_pair.second)) {
                duplicate_symbol(sym_pair.second);
            }
        }

        Vec<char*> data_member_names;
        data_member_names.reserve(al, x->n_members);
        for (size_t i=0; i<x->n_members; i++) {
            data_member_names.push_back(al, x->m_members[i]);
        }

        ASR::expr_t *m_alignment = duplicate_expr(x->m_alignment);

        ASR::asr_t *result = ASR::make_Struct_t(al, x->base.base.loc,
            current_scope, s2c(al, new_sym_name),
            nullptr,
            nullptr, 0,
            data_member_names.p, data_member_names.size(), nullptr, 0,
            x->m_abi, x->m_access, x->m_is_packed, x->m_is_abstract,
            x->m_is_sequence,
            nullptr, 0, m_alignment, nullptr, nullptr, 0, nullptr, x->m_is_sealed,
            x->m_trait_obligations, x->n_trait_obligations, nullptr,
            x->m_qualified_name);
        ASR::symbol_t* struct_sym = ASR::down_cast<ASR::symbol_t>(result);
        ASR::ttype_t* struct_signature = ASRUtils::make_StructType_t_util(al, x->base.base.loc, struct_sym, true);
        ASR::Struct_t* struct_ = ASR::down_cast<ASR::Struct_t>(struct_sym);
        struct_->m_struct_signature = struct_signature;
        result = (ASR::asr_t*) struct_sym;

        ASR::symbol_t *t = ASR::down_cast<ASR::symbol_t>(result);
        func_scope->add_symbol(new_sym_name, t);
        context_map[x->m_name] = new_sym_name;

        for (auto const &sym_pair: x->m_symtab->get_scope()) {
            if (ASR::is_a<ASR::StructMethodDeclaration_t>(*sym_pair.second)) {
                duplicate_symbol(sym_pair.second);
            }
        }

        return t;
    }

    ASR::symbol_t* duplicate_symbol(ASR::symbol_t* x) {
        std::string sym_name = ASRUtils::symbol_name(x);

        if (symbol_subs.find(sym_name) != symbol_subs.end()) {
            return symbol_subs[sym_name];
        }

        if (current_scope->get_symbol(sym_name) != nullptr) {
            return current_scope->get_symbol(sym_name);
        }

        ASR::symbol_t* new_symbol = nullptr;
        switch (x->type) {
            case ASR::symbolType::Variable: {
                new_symbol = duplicate_Variable(ASR::down_cast<ASR::Variable_t>(x));
                break;
            }
            case ASR::symbolType::ExternalSymbol: {
                new_symbol = duplicate_ExternalSymbol(ASR::down_cast<ASR::ExternalSymbol_t>(x));
                break;
            }
            case ASR::symbolType::StructMethodDeclaration: {
                new_symbol = duplicate_StructMethodDeclaration(ASR::down_cast<ASR::StructMethodDeclaration_t>(x));
                break;
            }
            default: {
                throw LCompilersException("Unsupported symbol for template instantiation");
            }
        }

        return new_symbol;
    }

    ASR::symbol_t* duplicate_Variable(ASR::Variable_t *x) {
        ASR::expr_t* var_expr = ASRUtils::EXPR(ASR::make_Var_t(al, x->base.base.loc, &x->base));
        ASR::ttype_t *new_type = substitute_type(var_expr, x->m_type);

        SetChar variable_dependencies_vec;
        variable_dependencies_vec.reserve(al, 1);
        ASRUtils::collect_variable_dependencies(al, variable_dependencies_vec, new_type);

        ASR::symbol_t* type_decl = nullptr;
        if (ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(new_type))) {
            std::string struct_name = ASRUtils::symbol_name(ASRUtils::symbol_get_past_external(ASRUtils::get_struct_sym_from_struct_expr(var_expr)));
            if (symbol_subs.find(struct_name) != symbol_subs.end()) {
               type_decl = symbol_subs[struct_name];
            } else {
                type_decl = x->m_type_declaration;
            }
        }

        ASR::symbol_t* s = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(al,
            x->base.base.loc, current_scope, s2c(al, x->m_name), variable_dependencies_vec.p,
            variable_dependencies_vec.size(), x->m_intent, nullptr, nullptr, x->m_storage,
            new_type, type_decl, x->m_abi, x->m_access, x->m_presence, x->m_value_attr,
            x->m_target_attr, x->m_contiguous_attr, x->m_bindc_name,
            x->m_is_volatile, x->m_is_asynchronous, x->m_is_protected,
            x->m_pass_attr, x->m_self_argument, x->m_codims, x->n_codims,
            nullptr, ASRUtils::duplicate_ignore_tkr(al, x->m_ignore_tkr)));
        current_scope->add_symbol(x->m_name, s);

        return s;
    }

    ASR::symbol_t* duplicate_ExternalSymbol(ASR::ExternalSymbol_t *x) {
        std::string m_name = x->m_module_name;
        if (context_map.find(m_name) != context_map.end()) {
            std::string new_m_name = context_map[m_name];
            std::string member_name = x->m_original_name;
            std::string new_x_name = "1_" + new_m_name + "_" + member_name;

            ASR::symbol_t* new_x = current_scope->get_symbol(new_x_name);
            if (new_x) { return new_x; }

            ASR::symbol_t* new_sym = current_scope->resolve_symbol(new_m_name);
            ASR::symbol_t* member_sym = ASRUtils::symbol_symtab(new_sym)->resolve_symbol(member_name);

            new_x = ASR::down_cast<ASR::symbol_t>(ASR::make_ExternalSymbol_t(
                al, x->base.base.loc, current_scope, s2c(al, new_x_name), member_sym,
                s2c(al, new_m_name), nullptr, 0, s2c(al, member_name), x->m_access));
            current_scope->add_symbol(new_x_name, new_x);
            context_map[x->m_name] = new_x_name;

            return new_x;
        }

        return ASR::down_cast<ASR::symbol_t>(ASR::make_ExternalSymbol_t(
            al, x->base.base.loc, x->m_parent_symtab, x->m_name, x->m_external,
            x->m_module_name, x->m_scope_names, x->n_scope_names, x->m_original_name, x->m_access));
    }

    // ASR::symbol_t* duplicate_StructMethodDeclaration(ASR::symbol_t *s) {
    ASR::symbol_t* duplicate_StructMethodDeclaration(ASR::StructMethodDeclaration_t *x) {
        std::string new_cp_name = func_scope->get_unique_name("__asr_" + new_sym_name + "_" + x->m_name, false);
        ASR::symbol_t *cp_proc = template_scope->get_symbol(x->m_name);
        SymbolInstantiator cp_t(al, context_map, type_subs, symbol_subs,
            func_scope, template_scope, new_cp_name);
        ASR::symbol_t *new_cp_proc = cp_t.instantiate_symbol(cp_proc);
        ASR::symbol_t *dispatch = nullptr;
        if (x->m_dispatch_proc) {
            std::string dispatch_name = func_scope->get_unique_name(
                new_cp_name + "_dispatch", false);
            SymbolInstantiator dispatch_t(al, context_map, type_subs, symbol_subs,
                func_scope, template_scope, dispatch_name);
            dispatch = dispatch_t.instantiate_symbol(x->m_dispatch_proc);
        }

        ASR::symbol_t *new_x = ASR::down_cast<ASR::symbol_t>(ASR::make_StructMethodDeclaration_t(
            al, x->base.base.loc, current_scope, x->m_name, x->m_self_argument,
            s2c(al, new_cp_name), new_cp_proc, x->m_abi, x->m_is_deferred, x->m_is_nopass,
            x->m_access, dispatch));
        current_scope->add_symbol(x->m_name, new_x);

        return new_x;
    }

    ASR::asr_t* duplicate_Var(ASR::Var_t *x) {
        std::string sym_name = ASRUtils::symbol_name(x->m_v);
        ASR::symbol_t* sym = duplicate_symbol(x->m_v);
        return ASR::make_Var_t(al, x->base.base.loc, sym);
    }

    ASR::asr_t* duplicate_ArrayItem(ASR::ArrayItem_t *x) {
        ASR::expr_t *m_v = duplicate_expr(x->m_v);
        ASR::expr_t *m_value = duplicate_expr(x->m_value);

        Vec<ASR::array_index_t> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            args.push_back(al, duplicate_array_index(x->m_args[i]));
        }

        ASR::ttype_t *type = substitute_type(&x->base, x->m_type);

        return ASRUtils::make_ArrayItem_t_util(al, x->base.base.loc, m_v, args.p, x->n_args,
            ASRUtils::type_get_past_pointer(
                ASRUtils::type_get_past_allocatable(type)), x->m_storage_format, m_value);
    }

    ASR::asr_t* duplicate_ArrayConstant(ASR::ArrayConstant_t *x) {
        Vec<ASR::expr_t*> m_args;
        m_args.reserve(al, ASRUtils::get_fixed_size_of_array(x->m_type));
        for (size_t i = 0; i < (size_t) ASRUtils::get_fixed_size_of_array(x->m_type); i++) {
            m_args.push_back(al, self().duplicate_expr(ASRUtils::fetch_ArrayConstant_value(al, x, i)));
        }
        ASR::ttype_t* m_type = substitute_type(&x->base, x->m_type);
        return ASRUtils::make_ArrayConstructor_t_util(al, x->base.base.loc, m_args.p, ASRUtils::get_fixed_size_of_array(x->m_type), m_type, x->m_storage_format);
    }

    ASR::asr_t* duplicate_ArrayConstructor(ASR::ArrayConstructor_t *x) {
        Vec<ASR::expr_t*> m_args;
        m_args.reserve(al, x->n_args);
        for (size_t i = 0; i < x->n_args; i++) {
            m_args.push_back(al, self().duplicate_expr(x->m_args[i]));
        }
        ASR::ttype_t* m_type = substitute_type(&x->base, x->m_type);
        return make_ArrayConstructor_t(al, x->base.base.loc, m_args.p, x->n_args, m_type, x->m_value, x->m_storage_format, nullptr);
    }

    ASR::asr_t* duplicate_ListItem(ASR::ListItem_t *x) {
        ASR::expr_t *m_a = duplicate_expr(x->m_a);
        ASR::expr_t *m_pos = duplicate_expr(x->m_pos);
        ASR::ttype_t *type = substitute_type(&x->base, x->m_type);
        ASR::expr_t *m_value = duplicate_expr(x->m_value);

        return ASR::make_ListItem_t(al, x->base.base.loc,
            m_a, m_pos, type, m_value);
    }

    ASR::array_index_t duplicate_array_index(ASR::array_index_t x) {
        ASR::expr_t *left = duplicate_expr(x.m_left);
        ASR::expr_t *right = duplicate_expr(x.m_right);
        ASR::expr_t *step = duplicate_expr(x.m_step);
        ASR::array_index_t result;
        result.loc = x.loc;
        result.m_left = left;
        result.m_right = right;
        result.m_step = step;
        return result;
    }

    ASR::asr_t* duplicate_Assignment(ASR::Assignment_t *x) {
        ASR::expr_t *target = duplicate_expr(x->m_target);
        ASR::expr_t *value = duplicate_expr(x->m_value);
        ASR::stmt_t *overloaded = duplicate_stmt(x->m_overloaded);
        ASR::ttype_t *target_type = target ? ASRUtils::expr_type(target) : nullptr;
        if (!overloaded && target_type &&
                ASR::is_a<ASR::TraitObjectType_t>(*ASRUtils::extract_type(target_type))) {
            return ASR::make_TraitAssignment_t(al, x->base.base.loc, target, value, nullptr);
        }
        return ASRUtils::make_Assignment_t_util(al, x->base.base.loc, target, value, overloaded, false, false);
    }

    ASR::asr_t* duplicate_DoLoop(ASR::DoLoop_t *x) {
        Vec<ASR::stmt_t*> m_body;
        m_body.reserve(al, x->n_body);
        for (size_t i=0; i<x->n_body; i++) {
            m_body.push_back(al, duplicate_stmt(x->m_body[i]));
        }
        ASR::do_loop_head_t head;
        head.m_v = duplicate_expr(x->m_head.m_v);
        head.m_start = duplicate_expr(x->m_head.m_start);
        head.m_end = duplicate_expr(x->m_head.m_end);
        head.m_increment = duplicate_expr(x->m_head.m_increment);
        head.loc = x->m_head.m_v->base.loc;
        return ASRUtils::make_DoLoop_t_util(al, x->base.base.loc, x->m_name, head, m_body.p, x->n_body, nullptr, 0);
    }

    ASR::asr_t* duplicate_Cast(ASR::Cast_t *x) {
        ASR::expr_t *arg = duplicate_expr(x->m_arg);
        ASR::ttype_t *type = substitute_type(x->m_arg, ASRUtils::expr_type(x->m_arg));
        if (ASRUtils::is_real(*type)) {
            return (ASR::asr_t*) arg;
        }
        return ASRUtils::make_Cast_t_value(al, x->base.base.loc, arg, ASR::cast_kindType::IntegerToReal, x->m_type);
    }

    ASR::asr_t* duplicate_FunctionCall(ASR::FunctionCall_t *x) {
        Vec<ASR::call_arg_t> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            ASR::call_arg_t new_arg;
            new_arg.loc = x->m_args[i].loc;
            new_arg.m_value = duplicate_expr(x->m_args[i].m_value);
            args.push_back(al, new_arg);
        }

        ASR::ttype_t* type = substitute_type(&x->base, x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        ASR::expr_t* dt = duplicate_expr(x->m_dt);
        if (dt && type && !ASRUtils::is_allocatable(type) &&
                ASRUtils::is_unlimited_polymorphic_type(type)) {
            ASR::ttype_t *dt_type = ASRUtils::type_get_past_pointer(ASRUtils::expr_type(dt));
            if (dt_type && ASR::is_a<ASR::FunctionType_t>(*dt_type)) {
                auto *ret = ASR::down_cast<ASR::FunctionType_t>(dt_type)->m_return_var_type;
                if (ret && ASRUtils::is_allocatable(ret) &&
                        ASRUtils::is_unlimited_polymorphic_type(
                            ASRUtils::type_get_past_allocatable(ret))) {
                    type = ASRUtils::duplicate_type(al, ret);
                }
            }
        }

        std::string call_name = ASRUtils::symbol_name(x->m_name);
        ASR::symbol_t *name = template_scope->get_symbol(call_name);

        if (ASRUtils::is_requirement_function(name)) {
            name = symbol_subs[call_name];
        } else if (context_map.find(call_name) != context_map.end()) {
            name = current_scope->resolve_symbol(context_map[call_name]);
        } else if (ASRUtils::is_generic_function(name)) {
            ASR::symbol_t *search_sym = current_scope->resolve_symbol(call_name);
            if (search_sym != nullptr && ASR::is_a<ASR::Function_t>(*search_sym)) {
                name = search_sym;
            } else {
                ASR::symbol_t* name2 = ASRUtils::symbol_get_past_external(name);
                std::string nested_func_name = func_scope->get_unique_name("__asr_" + call_name, false);
                SymbolInstantiator nested(al, context_map, type_subs, symbol_subs, func_scope, template_scope, nested_func_name);
                name = nested.instantiate_symbol(name2);
                name = nested.instantiate_body(ASR::down_cast<ASR::Function_t>(name), ASR::down_cast<ASR::Function_t>(name2));
                context_map[call_name] = nested_func_name;
            }
        } else {
            name = current_scope->get_symbol(call_name);
            if (!name) {
                throw LCompilersException("Cannot handle instantiation for the function call " + call_name);
            }
        }
        if (ASRUtils::symbol_parent_symtab(name)->get_counter() != current_scope->get_counter() && !ASR::is_a<ASR::ExternalSymbol_t>(*name)) {
            ADD_ASR_DEPENDENCIES(current_scope, name, dependencies);
        }
        return ASRUtils::make_FunctionCall_t_util(al, x->base.base.loc, name, x->m_original_name,
            args.p, args.size(), type, value, dt);
    }

    ASR::asr_t* duplicate_SubroutineCall(ASR::SubroutineCall_t *x) {
        Vec<ASR::call_arg_t> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            ASR::call_arg_t new_arg;
            new_arg.loc = x->m_args[i].loc;
            new_arg.m_value = duplicate_expr(x->m_args[i].m_value);
            args.push_back(al, new_arg);
        }

        ASR::expr_t* dt = duplicate_expr(x->m_dt);

        std::string call_name = ASRUtils::symbol_name(x->m_name);
        ASR::symbol_t *name = template_scope->get_symbol(call_name);

        if (ASRUtils::is_requirement_function(name)) {
            name = symbol_subs[call_name];
        } else if (context_map.find(call_name) != context_map.end()) {
            name = current_scope->resolve_symbol(context_map[call_name]);
        } else if (ASRUtils::is_generic_function(name)) {
            ASR::symbol_t *search_sym = current_scope->resolve_symbol(call_name);
            if (search_sym != nullptr) {
                name = search_sym;
            } else {
                ASR::symbol_t* name2 = ASRUtils::symbol_get_past_external(name);
                std::string nested_func_name = current_scope->get_unique_name("__asr_" + call_name, false);
                SymbolInstantiator nested(al, context_map, type_subs, symbol_subs, func_scope, template_scope, nested_func_name);
                name = nested.instantiate_symbol(name2);
                name = nested.instantiate_body(ASR::down_cast<ASR::Function_t>(name), ASR::down_cast<ASR::Function_t>(name2));
                context_map[call_name] = nested_func_name;
            }
        } else {
            name = current_scope->get_symbol(call_name);
            if (!name) {
                throw LCompilersException("Cannot handle instantiation for the function call " + call_name);
            }
        }
        if (ASRUtils::symbol_parent_symtab(name)->get_counter() != current_scope->get_counter() && !ASR::is_a<ASR::ExternalSymbol_t>(*name)) {
            ADD_ASR_DEPENDENCIES(current_scope, name, dependencies);
        }
        return ASRUtils::make_SubroutineCall_t_util(al, x->base.base.loc, name /* change this */,
            x->m_original_name, args.p, args.size(), dt, nullptr, false);
    }

    ASR::asr_t* duplicate_StructInstanceMember(ASR::StructInstanceMember_t *x) {
        ASR::expr_t *v = duplicate_expr(x->m_v);
        ASR::ttype_t *t = substitute_type(&x->base, x->m_type);
        ASR::expr_t *value = duplicate_expr(x->m_value);
        ASR::symbol_t *s = duplicate_symbol(x->m_m);
        return ASR::make_StructInstanceMember_t(al, x->base.base.loc,
            v, s, t, value);
    }

    ASR::asr_t* duplicate_ArrayPhysicalCast(ASR::ArrayPhysicalCast_t *x) {
        ASR::expr_t *arg = duplicate_expr(x->m_arg);
        ASR::ttype_t *ttype = substitute_type(&x->base, x->m_type);
        if (ASR::is_a<ASR::Array_t>(*ttype)) {
            ASR::Array_t *arr_type = ASR::down_cast<ASR::Array_t>(ttype);
            if (arr_type->m_physical_type != x->m_new) {
                ttype = ASRUtils::duplicate_type(al, ttype, nullptr, x->m_new, true);
            }
        }
        ASR::expr_t *value = duplicate_expr(x->m_value);
        return ASR::make_ArrayPhysicalCast_t(al, x->base.base.loc,
            arg, x->m_old, x->m_new, ttype, value);
    }

    ASR::ttype_t* substitute_type(ASR::expr_t* expr, ASR::ttype_t *ttype) {
        switch (ttype->type) {
            case (ASR::ttypeType::TypeParameter) : {
                ASR::TypeParameter_t *param = ASR::down_cast<ASR::TypeParameter_t>(ttype);
                ASR::ttype_t *t = type_subs[param->m_param];
                switch (t->type) {
                    case ASR::ttypeType::Integer: {
                        ASR::Integer_t* tnew = ASR::down_cast<ASR::Integer_t>(t);
                        t = ASRUtils::TYPE(ASR::make_Integer_t(al, t->base.loc, tnew->m_kind));
                        break;
                    }
                    case ASR::ttypeType::Real: {
                        ASR::Real_t* tnew = ASR::down_cast<ASR::Real_t>(t);
                        t = ASRUtils::TYPE(ASR::make_Real_t(al, t->base.loc, tnew->m_kind));
                        break;
                    }
                    case ASR::ttypeType::String: {
                        ASR::String_t* tnew = ASR::down_cast<ASR::String_t>(t);
                        t = ASRUtils::TYPE(ASR::make_String_t(al, t->base.loc,
                                    tnew->m_kind, tnew->m_len,
                                    tnew->m_len_kind,
                                    ASR::string_physical_typeType::DescriptorString));
                        break;
                    }
                    case ASR::ttypeType::Complex: {
                        ASR::Complex_t* tnew = ASR::down_cast<ASR::Complex_t>(t);
                        t = ASRUtils::TYPE(ASR::make_Complex_t(al, t->base.loc, tnew->m_kind));
                        break;
                    }
                    case ASR::ttypeType::TypeParameter: {
                        ASR::TypeParameter_t* tnew = ASR::down_cast<ASR::TypeParameter_t>(t);
                        t = ASRUtils::TYPE(ASR::make_TypeParameter_t(al, t->base.loc,
                            tnew->m_param, tnew->m_deferred_attr, tnew->m_is_class));
                        break;
                    }
                    default: {
                        LCOMPILERS_ASSERT(false);
                    }
                }
                return t;
            }
            case (ASR::ttypeType::List) : {
                ASR::List_t *tlist = ASR::down_cast<ASR::List_t>(ttype);
                return ASRUtils::TYPE(ASR::make_List_t(al, ttype->base.loc,
                    substitute_type(expr, tlist->m_type)));
            }
            case (ASR::ttypeType::StructType) : {
                ASR::StructType_t *s = ASR::down_cast<ASR::StructType_t>(ttype);
                std::string struct_name = ASRUtils::symbol_name(ASRUtils::symbol_get_past_external(ASRUtils::get_struct_sym_from_struct_expr(expr)));
                if (context_map.find(struct_name) != context_map.end()) {
                    std::string new_struct_name = context_map[struct_name];
                    ASR::symbol_t *sym = func_scope->resolve_symbol(new_struct_name);
                    return ASRUtils::make_StructType_t_util(al, s->base.base.loc, sym, s->m_is_cstruct);
                } else {
                    return ttype;
                }
            }
            case (ASR::ttypeType::Array) : {
                ASR::Array_t *a = ASR::down_cast<ASR::Array_t>(ttype);
                ASR::ttype_t *t = substitute_type(expr, a->m_type);
                ASR::array_physical_typeType phys = a->m_physical_type;
                ASR::dimension_t* m_dims = nullptr;
                size_t n_dims = ASRUtils::extract_dimensions_from_ttype(ttype, m_dims);
                Vec<ASR::dimension_t> new_dims;
                new_dims.reserve(al, n_dims);
                for (size_t i = 0; i < n_dims; i++) {
                    ASR::dimension_t old_dim = m_dims[i];
                    ASR::dimension_t new_dim;
                    new_dim.loc = old_dim.loc;
                    new_dim.m_start = duplicate_expr(old_dim.m_start);
                    new_dim.m_length = duplicate_expr(old_dim.m_length);
                    new_dims.push_back(al, new_dim);
                }
                if (phys == ASR::array_physical_typeType::DescriptorArray) {
                    return ASRUtils::make_Array_t_util(al, t->base.loc,
                        t, new_dims.p, new_dims.size());
                }
                return ASRUtils::make_Array_t_util(al, t->base.loc,
                    t, new_dims.p, new_dims.size(), ASR::abiType::Source,
                    false, phys, true);
            }
            case (ASR::ttypeType::Allocatable): {
                ASR::Allocatable_t *a = ASR::down_cast<ASR::Allocatable_t>(ttype);
                return ASRUtils::TYPE(ASRUtils::make_Allocatable_t_util(al, ttype->base.loc,
                    substitute_type(expr, a->m_type)));
            }
            default : return ttype;
        }
    }

};

ASR::symbol_t* instantiate_symbol(Allocator &al,
        std::map<std::string, std::string>& context_map,
        std::map<std::string, ASR::ttype_t*> type_subs,
        std::map<std::string, ASR::symbol_t*> symbol_subs,
        SymbolTable *current_scope, SymbolTable* template_scope,
        std::string new_sym_name, ASR::symbol_t *sym) {
    ASR::symbol_t* sym2 = ASRUtils::symbol_get_past_external(sym);
    SymbolInstantiator t(al, context_map, type_subs, symbol_subs,
        current_scope, template_scope, new_sym_name);
    return t.instantiate_symbol(sym2);
}

ASR::symbol_t* instantiate_function_body(Allocator &al,
        std::map<std::string, std::string>& context_map,
        std::map<std::string, ASR::ttype_t*> type_subs,
        std::map<std::string, ASR::symbol_t*> symbol_subs,
        SymbolTable *current_scope, SymbolTable *template_scope,
        ASR::Function_t *new_f, ASR::Function_t *f) {
    SymbolInstantiator t(al, context_map, type_subs, symbol_subs,
        current_scope, template_scope, new_f->m_name);
    return t.instantiate_body(new_f, f);
}

ASR::symbol_t* rename_symbol(Allocator &al,
        std::map<std::string, ASR::ttype_t*> &type_subs,
        SymbolTable *current_scope,
        std::string new_sym_name, ASR::symbol_t *sym) {
    SymbolRenamer t(al, type_subs, current_scope, new_sym_name);
    return t.rename_symbol(sym);
}

bool check_restriction(Allocator& al, std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs,
        std::map<std::string, ASR::symbol_t*> &symbol_subs,
        ASR::Function_t *f, ASR::symbol_t *sym_arg) {
    std::string f_name = f->m_name;
    ASR::Function_t *arg = ASR::down_cast<ASR::Function_t>(ASRUtils::symbol_get_past_external(sym_arg));
    std::string arg_name = arg->m_name;
    if (f->n_args != arg->n_args) {
        return false;
    }
    for (size_t i = 0; i < f->n_args; i++) {
        ASR::ttype_t *f_param = ASRUtils::expr_type(f->m_args[i]);
        ASR::ttype_t *arg_param = ASRUtils::expr_type(arg->m_args[i]);
        if (ASR::is_a<ASR::TypeParameter_t>(*f_param)) {
            ASR::TypeParameter_t *f_tp
                = ASR::down_cast<ASR::TypeParameter_t>(f_param);
            if (!ASRUtils::check_equal_type(type_subs[f_tp->m_param].first,
                                            arg_param, ASRUtils::get_expr_from_sym(al, type_subs[f_tp->m_param].second), arg->m_args[i])) {
                return false;
            }
        }
    }
    if (f->m_return_var) {
        if (!arg->m_return_var) {
            return false;
        }
        ASR::ttype_t *f_ret = ASRUtils::expr_type(f->m_return_var);
        ASR::ttype_t *arg_ret = ASRUtils::expr_type(arg->m_return_var);
        if (ASR::is_a<ASR::TypeParameter_t>(*f_ret)) {
            ASR::TypeParameter_t *return_tp
                = ASR::down_cast<ASR::TypeParameter_t>(f_ret);
            if (!ASRUtils::check_equal_type(type_subs[return_tp->m_param].first, arg_ret,
                 ASRUtils::get_expr_from_sym(al, type_subs[return_tp->m_param].second), arg->m_return_var)) {
                return false;
            }
        }
    } else {
        if (arg->m_return_var) {
            return false;
        }
    }
    symbol_subs[f_name] = sym_arg;
    return true;
}

} // namespace LPython

namespace LFortran {

class SymbolRenamer : public ASR::BaseExprStmtDuplicator<SymbolRenamer>
{
public:
    SymbolTable* current_scope;
    std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &type_subs;
    std::string new_sym_name;

    SymbolRenamer(Allocator& al, std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>>& type_subs,
            SymbolTable* current_scope, std::string new_sym_name):
        BaseExprStmtDuplicator(al),
        current_scope{current_scope},
        type_subs{type_subs},
        new_sym_name{new_sym_name}
        {}

    ASR::symbol_t* rename_symbol(ASR::symbol_t *x) {
        switch (x->type) {
            case (ASR::symbolType::Variable): {
                ASR::Variable_t *v = ASR::down_cast<ASR::Variable_t>(x);
                return rename_Variable(v);
            }
            case (ASR::symbolType::Function): {
                if (current_scope->get_symbol(new_sym_name)) {
                    return current_scope->get_symbol(new_sym_name);
                }
                ASR::Function_t *f = ASR::down_cast<ASR::Function_t>(x);
                return rename_Function(f);
            }
            default: {
                std::string sym_name = ASRUtils::symbol_name(x);
                throw new LCompilersException("Symbol renaming not supported "
                    " for " + sym_name);
            }
        }
    }

    ASR::symbol_t* rename_Variable(ASR::Variable_t *x) {
        ASR::ttype_t *t = x->m_type;
        ASR::dimension_t* tp_m_dims = nullptr;
        int tp_n_dims = checked_integer_cast<int>(ASRUtils::extract_dimensions_from_ttype(t, tp_m_dims));

        if (ASR::is_a<ASR::TypeParameter_t>(*t)) {
            ASR::TypeParameter_t *tp = ASR::down_cast<ASR::TypeParameter_t>(t);
            if (type_subs.find(tp->m_param) != type_subs.end()) {
                t = ASRUtils::make_Array_t_util(al, tp->base.base.loc,
                    ASRUtils::duplicate_type(al, type_subs[tp->m_param].first),
                    tp_m_dims, tp_n_dims);
            } else {
                t = ASRUtils::make_Array_t_util(al, tp->base.base.loc, ASRUtils::TYPE(
                    ASR::make_TypeParameter_t(al, tp->base.base.loc,
                    s2c(al, new_sym_name), tp->m_deferred_attr,
                    tp->m_is_class)), tp_m_dims, tp_n_dims);
                type_subs[tp->m_param].first = t;
            }
        }

        if (current_scope->get_symbol(new_sym_name)) {
            return current_scope->get_symbol(new_sym_name);
        }

        ASR::symbol_t* new_v = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(
            al, x->base.base.loc,
            current_scope, s2c(al, new_sym_name), x->m_dependencies,
            x->n_dependencies, x->m_intent, x->m_symbolic_value,
            x->m_value, x->m_storage, t, x->m_type_declaration,
            x->m_abi, x->m_access, x->m_presence, x->m_value_attr,
            x->m_target_attr, x->m_contiguous_attr, x->m_bindc_name,
            x->m_is_volatile, x->m_is_asynchronous, x->m_is_protected,
            x->m_pass_attr, x->m_self_argument, x->m_codims, x->n_codims,
            nullptr, ASRUtils::duplicate_ignore_tkr(al, x->m_ignore_tkr)));

        current_scope->add_symbol(new_sym_name, new_v);

        return new_v;
    }

    ASR::symbol_t* rename_Function(ASR::Function_t *x) {
        ASR::FunctionType_t* ftype = ASR::down_cast<ASR::FunctionType_t>(x->m_function_signature);

        SymbolTable* parent_scope = current_scope;
        current_scope = al.make_new<SymbolTable>(parent_scope);

        Vec<ASR::expr_t*> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            ASR::expr_t *new_arg = duplicate_expr(x->m_args[i]);
            args.push_back(al, new_arg);
        }

        ASR::expr_t *new_return_var_ref = nullptr;
        if (x->m_return_var != nullptr) {
            new_return_var_ref = duplicate_expr(x->m_return_var);
        }

        ASR::symbol_t *new_f = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Function_t_util(
            al, x->base.base.loc, current_scope, s2c(al, new_sym_name), x->m_dependencies,
            x->n_dependencies, args.p, args.size(), nullptr, 0, new_return_var_ref, ftype->m_abi,
            x->m_access, ftype->m_deftype, ftype->m_bindc_name, ftype->m_elemental,
            ftype->m_pure, ftype->m_module, ftype->m_inline, ftype->m_static, ftype->m_restrictions,
            ftype->n_restrictions, ftype->m_is_restriction, x->m_deterministic, x->m_side_effect_free));

        parent_scope->add_symbol(new_sym_name, new_f);
        current_scope = parent_scope;

        return new_f;
    }

    ASR::asr_t* duplicate_Var(ASR::Var_t *x) {
        std::string sym_name = ASRUtils::symbol_name(x->m_v);
        ASR::symbol_t* sym = duplicate_symbol(x->m_v);
        return ASR::make_Var_t(al, x->base.base.loc, sym);
    }

    ASR::symbol_t* duplicate_symbol(ASR::symbol_t *x) {
        ASR::symbol_t* new_symbol = nullptr;
        switch (x->type) {
            case ASR::symbolType::Variable: {
                new_symbol = duplicate_Variable(ASR::down_cast<ASR::Variable_t>(x));
                break;
            }
            default: {
                throw LCompilersException("Unsupported symbol for symbol renaming");
            }
        }
        return new_symbol;
    }

    ASR::symbol_t* duplicate_Variable(ASR::Variable_t *x) {
        ASR::symbol_t *v = current_scope->get_symbol(x->m_name);
        if (!v) {
            ASR::ttype_t *t = substitute_type(ASRUtils::EXPR(ASR::make_Var_t(al, x->base.base.loc, &x->base)), x->m_type);
            v = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(
                al, x->base.base.loc, current_scope, x->m_name, x->m_dependencies,
                x->n_dependencies, x->m_intent, x->m_symbolic_value,
                x->m_value, x->m_storage, t, x->m_type_declaration,
                x->m_abi, x->m_access, x->m_presence, x->m_value_attr,
                x->m_target_attr, x->m_contiguous_attr, x->m_bindc_name,
                x->m_is_volatile, x->m_is_asynchronous, x->m_is_protected,
                x->m_pass_attr, x->m_self_argument, x->m_codims, x->n_codims,
                nullptr, ASRUtils::duplicate_ignore_tkr(al, x->m_ignore_tkr)));
            current_scope->add_symbol(x->m_name, v);
        }
        return v;
    }

    ASR::ttype_t* substitute_type(ASR::expr_t* expr, ASR::ttype_t *ttype) {
        switch (ttype->type) {
            case (ASR::ttypeType::TypeParameter) : {
                ASR::TypeParameter_t *tp = ASR::down_cast<ASR::TypeParameter_t>(ttype);
                LCOMPILERS_ASSERT(type_subs.find(tp->m_param) != type_subs.end());
                // TODO: StructType - set the symbol here
                return ASRUtils::substitute_class_type_parameter(al, tp,
                    ASRUtils::duplicate_type(al, type_subs[tp->m_param].first),
                    type_subs[tp->m_param].second);
            }
            case (ASR::ttypeType::Array) : {
                ASR::Array_t *a = ASR::down_cast<ASR::Array_t>(ttype);
                ASR::ttype_t *t = substitute_type(expr, a->m_type);
                ASR::array_physical_typeType phys = a->m_physical_type;
                ASR::dimension_t* m_dims = nullptr;
                size_t n_dims = ASRUtils::extract_dimensions_from_ttype(ttype, m_dims);
                Vec<ASR::dimension_t> new_dims;
                new_dims.reserve(al, n_dims);
                for (size_t i = 0; i < n_dims; i++) {
                    ASR::dimension_t old_dim = m_dims[i];
                    ASR::dimension_t new_dim;
                    new_dim.loc = old_dim.loc;
                    new_dim.m_start = duplicate_expr(old_dim.m_start);
                    new_dim.m_length = duplicate_expr(old_dim.m_length);
                    new_dims.push_back(al, new_dim);
                }
                if (phys == ASR::array_physical_typeType::DescriptorArray) {
                    return ASRUtils::make_Array_t_util(al, t->base.loc,
                        t, new_dims.p, new_dims.size());
                }
                return ASRUtils::make_Array_t_util(al, t->base.loc,
                    t, new_dims.p, new_dims.size(), ASR::abiType::Source,
                    false, phys, true);
            }
            default : return ttype;
        }
    }

};

// The nested template's own parameters are not bound by the enclosing
// instantiation: they stay deferred (and shadow any enclosing parameter of the
// same name) until the nested template is instantiated itself.
static std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>>
nested_template_type_subs(ASR::Template_t* x,
        const std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &type_subs) {
    std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> result = type_subs;
    for (size_t i=0; i<x->n_args; i++) {
        result.erase(x->m_args[i]);
    }
    return result;
}

// A procedure defined in the template itself, as opposed to a template
// parameter (a requirement's procedure), which is substituted by the
// instantiation's argument.
static bool is_template_procedure(ASR::symbol_t* s) {
    ASR::symbol_t* owner = ASRUtils::get_asr_owner(s);
    if (owner == nullptr || !ASR::is_a<ASR::Template_t>(*owner)
            || !ASR::is_a<ASR::Function_t>(*s)
            || ASRUtils::get_FunctionType(s)->m_deftype
                != ASR::deftypeType::Implementation) {
        return false;
    }
    ASR::Template_t* t = ASR::down_cast<ASR::Template_t>(owner);
    std::string name = ASRUtils::symbol_name(s);
    for (size_t i = 0; i < t->n_args; i++) {
        if (name == t->m_args[i]) {
            return false;
        }
    }
    return true;
}

// Type declarations are input-typed symbols, but not procedure dummies.
// A serialized forwarding copy can rename their types without renaming the declarations.
static bool is_erased_binder_alias(ASR::symbol_t *symbol,
        const std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &types) {
    if (!ASR::is_a<ASR::Variable_t>(*symbol)) return false;
    auto *variable = ASR::down_cast<ASR::Variable_t>(symbol);
    if (!ASR::is_a<ASR::TypeParameter_t>(*variable->m_type) ||
            variable->m_intent != ASR::intentType::In) return false;
    auto *parameter = ASR::down_cast<ASR::TypeParameter_t>(variable->m_type);
    auto type = types.find(parameter->m_param);
    if (type == types.end() || (!ASR::is_a<ASR::TraitObjectType_t>(*type->second.first) &&
            !ASR::is_a<ASR::TraitErasedType_t>(*type->second.first) &&
            !ASR::is_a<ASR::TraitDescriptorType_t>(*type->second.first))) return false;
    auto *owner = ASRUtils::get_asr_owner(symbol);
    if (!owner || !ASR::is_a<ASR::Function_t>(*owner)) return false;
    auto *function = ASR::down_cast<ASR::Function_t>(owner);
    auto *generic = ASRUtils::get_asr_owner(owner);
    if (!generic || !ASR::is_a<ASR::Template_t>(*generic)) return false;
    for (size_t i = 0; i < function->n_args; i++) {
        if (&ASRUtils::EXPR2VAR(function->m_args[i])->base == symbol) return false;
    }
    return !function->m_return_var ||
        &ASRUtils::EXPR2VAR(function->m_return_var)->base != symbol;
}

// The erased binders of a dictionary instantiation of a procedure of a
// template: each erased parameter and its binder's dictionary contract, in
// the template's binder order.
static std::vector<std::pair<std::string, ASR::TraitDictionaryContract_t*>>
erased_dictionary_binders(ASR::symbol_t *procedure,
        const std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &types) {
    std::vector<std::pair<std::string, ASR::TraitDictionaryContract_t*>> result;
    ASR::symbol_t *owner = ASRUtils::get_asr_owner(procedure);
    if (!owner || !ASR::is_a<ASR::Template_t>(*owner)) return result;
    auto *generic = ASR::down_cast<ASR::Template_t>(owner);
    for (size_t i = 0; i < generic->n_args; i++) {
        auto found = types.find(generic->m_args[i]);
        if (found == types.end() || !found->second.first ||
                !ASR::is_a<ASR::TraitErasedType_t>(*found->second.first)) continue;
        auto *contract = ASRUtils::trait_parameter_dictionary(
            generic->m_symtab->get_symbol(generic->m_args[i]));
        if (!contract) continue;
        result.push_back({ASR::down_cast<ASR::TraitErasedType_t>(
            found->second.first)->m_parameter, contract});
    }
    return result;
}

// The trait parameters of a procedure of a template that an erased
// instantiation passes descriptors for (E10), in the template's binder order,
// by the names of the erased parameters they are bound to.
static std::vector<std::string>
erased_descriptor_binders(ASR::symbol_t *procedure,
        const std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &types) {
    std::vector<std::string> result;
    ASR::symbol_t *owner = ASRUtils::get_asr_owner(procedure);
    if (!owner || !ASR::is_a<ASR::Template_t>(*owner)) return result;
    auto *generic = ASR::down_cast<ASR::Template_t>(owner);
    for (size_t i = 0; i < generic->n_args; i++) {
        auto found = types.find(generic->m_args[i]);
        if (found == types.end() || !found->second.first ||
                !ASR::is_a<ASR::TraitDescriptorType_t>(*found->second.first)) continue;
        result.push_back(ASR::down_cast<ASR::TraitDescriptorType_t>(
            found->second.first)->m_parameter);
    }
    return result;
}

// A dictionary contract's slot interface, or nullptr.
static ASR::Function_t *trait_dictionary_slot_interface(ASR::symbol_t *symbol) {
    symbol = symbol ? ASRUtils::symbol_get_past_external(symbol) : nullptr;
    if (!symbol || !ASR::is_a<ASR::Function_t>(*symbol)) return nullptr;
    auto *owner = ASRUtils::get_asr_owner(symbol);
    return owner && ASR::is_a<ASR::TraitDictionaryContract_t>(*owner)
        ? ASR::down_cast<ASR::Function_t>(symbol) : nullptr;
}

// A variable, such as a named constant, declared in the template itself, as
// opposed to a deferred constant, which is substituted by the instantiation's
// argument.
static bool is_template_variable(ASR::symbol_t* s) {
    ASR::symbol_t* owner = ASRUtils::get_asr_owner(s);
    return owner != nullptr && ASR::is_a<ASR::Template_t>(*owner)
        && ASR::is_a<ASR::Variable_t>(*s)
        && !ASRUtils::is_template_arg(owner, ASRUtils::symbol_name(s));
}

// The scope of the template whose entity `s` is: the scope declaring it,
// except for a deferred procedure that a template nested in another one
// requires under a name that is not one of its own deferred arguments. That
// procedure stands for the deferred argument of the same name of an
// enclosing template.
static SymbolTable* entity_template_scope(ASR::symbol_t* s) {
    SymbolTable* scope = ASRUtils::symbol_parent_symtab(s);
    if (!ASR::is_a<ASR::Function_t>(*s)
            || !ASRUtils::get_FunctionType(s)->m_is_restriction) {
        return scope;
    }
    std::string name = ASRUtils::symbol_name(s);
    for (SymbolTable* t = scope; t != nullptr; t = t->parent) {
        if (t->asr_owner != nullptr && ASR::is_a<ASR::symbol_t>(*t->asr_owner)
                && ASR::is_a<ASR::Template_t>(
                    *ASR::down_cast<ASR::symbol_t>(t->asr_owner))
                && ASRUtils::is_template_arg(
                    ASR::down_cast<ASR::symbol_t>(t->asr_owner), name)) {
            return t;
        }
    }
    return scope;
}

// Whether `s` is an entity of a template nested in the template whose scope
// is `template_scope`. Instantiating that template copies the nested
// template, entities included, rather than instantiating it.
static bool is_nested_template_entity(SymbolTable* template_scope,
        ASR::symbol_t* s) {
    ASR::symbol_t* owner = ASRUtils::get_asr_owner(s);
    if (owner == nullptr || !ASR::is_a<ASR::Template_t>(*owner)) {
        return false;
    }
    SymbolTable* scope = entity_template_scope(s);
    if (scope == template_scope) {
        return false;
    }
    for (; scope != nullptr; scope = scope->parent) {
        if (scope == template_scope) {
            return true;
        }
    }
    return false;
}

// Whether `s` is a named constant without a value, such as a deferred
// constant, of a template that encloses both the template being
// instantiated, whose scope is `template_scope`, and the scope
// `target_scope` of the instantiation: e.g. `n` of `outer`, used by a
// template nested in `outer` and instantiated in one of its procedures. A
// copy would have no value either, so the instantiation refers to it by
// host association, and instantiating `outer` substitutes it. The
// enclosing template is still being defined, so its scope is not yet owned
// by the Template.
static bool is_enclosing_valueless_constant(SymbolTable* template_scope,
        SymbolTable* target_scope, ASR::symbol_t* s) {
    if (!ASR::is_a<ASR::Variable_t>(*s)) {
        return false;
    }
    ASR::Variable_t* v = ASR::down_cast<ASR::Variable_t>(s);
    if (v->m_storage != ASR::storage_typeType::Parameter
            || v->m_value != nullptr || v->m_parent_symtab == template_scope) {
        return false;
    }
    bool encloses_template = false;
    for (SymbolTable* t = template_scope; t != nullptr; t = t->parent) {
        encloses_template = encloses_template || t == v->m_parent_symtab;
    }
    bool encloses_target = false;
    for (SymbolTable* t = target_scope; t != nullptr; t = t->parent) {
        encloses_target = encloses_target || t == v->m_parent_symtab;
    }
    return encloses_template && encloses_target;
}

// Collects the procedures called in a declaration.
class DeclarationCallCollector
    : public ASR::BaseWalkVisitor<DeclarationCallCollector>
{
public:
    std::vector<ASR::symbol_t*> procedures;

    void collect(const ASR::Variable_t &x) {
        visit_ttype(*x.m_type);
        if (x.m_symbolic_value) {
            visit_expr(*x.m_symbolic_value);
        }
        if (x.m_value) {
            visit_expr(*x.m_value);
        }
    }

    void visit_FunctionCall(const ASR::FunctionCall_t &x) {
        procedures.push_back(x.m_name);
        ASR::BaseWalkVisitor<DeclarationCallCollector>::visit_FunctionCall(x);
    }
};

// A block of a template procedure is instantiated as a block of the
// instantiated procedure, so `new_scope` corresponds to `old_scope` of the
// template. Returns the instantiated scope that
// corresponds to `scope`, a scope enclosing `old_scope`, by leaving the
// blocks between them; other scopes are left to the callers.
static SymbolTable* instantiated_enclosing_scope(SymbolTable* old_scope,
        SymbolTable* new_scope, SymbolTable* scope) {
    while (old_scope != nullptr && old_scope != scope
            && old_scope->asr_owner != nullptr
            && ASR::is_a<ASR::symbol_t>(*old_scope->asr_owner)
            && (ASR::is_a<ASR::AssociateBlock_t>(
                *ASR::down_cast<ASR::symbol_t>(old_scope->asr_owner)) ||
                ASR::is_a<ASR::Block_t>(
                *ASR::down_cast<ASR::symbol_t>(old_scope->asr_owner)))) {
        LCOMPILERS_ASSERT(new_scope->parent != nullptr);
        old_scope = old_scope->parent;
        new_scope = new_scope->parent;
    }
    return new_scope;
}

// Makes the structure constructor or constant `result` construct
// `local_type`, the instance of the procedure-local type it constructed in
// the template, if not nullptr.
template <typename T>
static ASR::asr_t* construct_local_type(Allocator& al, ASR::asr_t* result,
        ASR::symbol_t* local_type) {
    if (local_type == nullptr) {
        return result;
    }
    T* c = ASR::down_cast2<T>(result);
    c->m_dt_sym = local_type;
    if (ASR::is_a<ASR::StructType_t>(*c->m_type)) {
        c->m_type = ASRUtils::make_StructType_t_util(al, c->m_type->base.loc,
            local_type, ASR::down_cast<ASR::StructType_t>(c->m_type)->m_is_cstruct);
    }
    return result;
}

// Ensures the derived type symbol of a structure constructor or constant is
// visible from `scope`, importing it as an ExternalSymbol when a template
// defined in another module is instantiated where the type is not in scope.
template <typename T>
static ASR::asr_t* make_constructor_dt_visible(Allocator& al, ASR::asr_t* result,
        SymbolTable* scope) {
    T* copy = ASR::down_cast2<T>(result);
    ASR::symbol_t* dt_sym = copy->m_dt_sym;
    if (dt_sym == nullptr || ASRUtils::is_visible_from(dt_sym, scope)) {
        return result;
    }
    ASR::symbol_t* definition = ASRUtils::symbol_get_past_external(dt_sym);
    ASR::symbol_t* reference = ASRUtils::import_symbol(al, definition, scope,
        ASR::accessType::Private, "1_");
    if (reference != dt_sym) {
        copy->m_dt_sym = reference;
        if (copy->m_type != nullptr && ASR::is_a<ASR::StructType_t>(*copy->m_type)) {
            copy->m_type = ASRUtils::make_StructType_t_util(al,
                copy->base.base.loc, reference,
                ASR::down_cast<ASR::StructType_t>(copy->m_type)->m_is_cstruct);
        }
    }
    if (copy->m_type != nullptr) {
        copy->m_type = ASRUtils::import_trait_type(al, copy->m_type, scope);
    }
    return result;
}

class SymbolInstantiator : public ASR::BaseExprStmtDuplicator<SymbolInstantiator>
{
public:
    SymbolTable* target_scope;                          // scope where the instantiation is
    SymbolTable* new_scope;                             // scope of the new symbol
    std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs;      // type name -> ASR type map based on instantiation's args
    std::map<std::string,ASR::symbol_t*>& symbol_subs;  // symbol name -> ASR symbol map based on instantiation's args
    std::string new_sym_name;                           // name for the new symbol
    ASR::symbol_t* sym;
    SetChar dependencies;
    // The scope of the template being instantiated. Only its own entities
    // are bound by symbol_subs; the templates nested in it are copied.
    SymbolTable* template_scope;
    // Where the errors found while evaluating the constant expressions of the
    // instantiation, such as a division by zero, are reported.
    diag::Diagnostics* diagnostics;
    // The template scope that target_scope instantiates, when known. It maps
    // host-associated variables of an enclosing template procedure to their
    // instantiated counterparts.
    SymbolTable* source_scope = nullptr;
    // Whether target_scope is the instance of the scope declaring sym, as for
    // an entity of an only-list or a dependency of the instantiation, rather
    // than e.g. a procedure that gets its own copy of a named constant of
    // the template.
    bool instantiates_own_scope = false;

    SymbolInstantiator(Allocator &al,
            SymbolTable* template_scope,
            SymbolTable* target_scope,
            std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs,
            std::map<std::string,ASR::symbol_t*>& symbol_subs,
            std::string new_sym_name, ASR::symbol_t* sym,
            diag::Diagnostics* diagnostics = nullptr):
        BaseExprStmtDuplicator(al),
        target_scope{target_scope},
        new_scope{target_scope},
        type_subs{type_subs},
        symbol_subs{symbol_subs},
        new_sym_name{new_sym_name}, sym{sym},
        template_scope{template_scope}, diagnostics{diagnostics}
        {}

    ASR::symbol_t* instantiate() {
        std::string sym_name = ASRUtils::symbol_name(sym);

        // Already instantiated into this scope? The new symbol is always added
        // under new_sym_name, so that is the name to look for. Looking for the
        // template's own name instead would match whatever else happens to carry
        // it in this scope -- in a main program that uses the module, the name is
        // use-associated to the Template itself, and returning that hands back a
        // Template where a Function is expected.
        // A local result variable must also take precedence over the substitution
        // for the same-named function when that function is renamed.
        if (target_scope->get_symbol(new_sym_name) != nullptr) {
            return target_scope->get_symbol(new_sym_name);
        }

        // if passed as instantiation's argument. The substitutions bind the
        // names of the instantiated template's own entities, so they do not
        // replace a same-named entity declared anywhere else: a member of a
        // derived type (components and type-bound procedures live in the
        // type's own namespace), a local entity or dummy argument of a
        // procedure, which hides the template's, or an entity of a template
        // nested in the instantiated one, which is copied with its own
        // deferred arguments. A named constant of the template has no
        // identity, so an only-list name for it is a new instance even if the
        // instantiation already has one, e.g. created for a component of a
        // type listed before it.
        bool is_template_entity = entity_template_scope(sym) == template_scope;
        bool is_new_constant = instantiates_own_scope && is_template_variable(sym)
            && ASR::down_cast<ASR::Variable_t>(sym)->m_storage
                == ASR::storage_typeType::Parameter;
        if (is_enclosing_valueless_constant(template_scope, target_scope, sym)) {
            return sym;
        }
        if (is_template_entity && !is_new_constant
                && symbol_subs.find(sym_name) != symbol_subs.end()) {
            ASR::symbol_t* added_sym = symbol_subs[sym_name];
            std::string added_sym_name = ASRUtils::symbol_name(added_sym);
            if (new_scope->resolve_symbol(added_sym_name)) {
                return new_scope->resolve_symbol(added_sym_name);
            }
        }

        switch (sym->type) {
            case (ASR::symbolType::ScopedVariableAttribute) : {
                auto *x = ASR::down_cast<ASR::ScopedVariableAttribute_t>(sym);
                SymbolInstantiator t(al, template_scope, target_scope,
                    type_subs, symbol_subs, ASRUtils::symbol_name(x->m_variable),
                    x->m_variable, diagnostics);
                t.source_scope = x->m_parent_symtab;
                ASR::symbol_t *variable = t.instantiate();
                ASR::symbol_t *attribute = ASR::down_cast<ASR::symbol_t>(
                    ASR::make_ScopedVariableAttribute_t(al, x->base.base.loc,
                        target_scope, s2c(al, new_sym_name), variable,
                        x->m_is_volatile, x->m_is_asynchronous));
                target_scope->add_symbol(new_sym_name, attribute);
                return attribute;
            }
            case (ASR::symbolType::Function) : {
                ASR::Function_t* x = ASR::down_cast<ASR::Function_t>(sym);
                return instantiate_Function(x);
            }
            case (ASR::symbolType::Variable) : {
                ASR::Variable_t* x = ASR::down_cast<ASR::Variable_t>(sym);
                ASR::symbol_t* host_var = reference_host_variable(x);
                if (host_var) {
                    return host_var;
                }
                return instantiate_Variable(x);
            }
            case (ASR::symbolType::Template) : {
                ASR::Template_t* x = ASR::down_cast<ASR::Template_t>(sym);
                return instantiate_Template(x);
            }
            case (ASR::symbolType::Struct) : {
                ASR::Struct_t* x = ASR::down_cast<ASR::Struct_t>(sym);
                return instantiate_Struct(x);
            }
            case (ASR::symbolType::ExternalSymbol) : {
                ASR::ExternalSymbol_t* x = ASR::down_cast<ASR::ExternalSymbol_t>(sym);
                return instantiate_ExternalSymbol(x);
            }
            case (ASR::symbolType::StructMethodDeclaration) : {
                ASR::StructMethodDeclaration_t* x = ASR::down_cast<ASR::StructMethodDeclaration_t>(sym);
                return instantiate_StructMethodDeclaration(x);
            }
            case (ASR::symbolType::CustomOperator) : {
                ASR::CustomOperator_t* x = ASR::down_cast<ASR::CustomOperator_t>(sym);
                return instantiate_CustomOperator(x);
            }
            case (ASR::symbolType::GenericProcedure) : {
                ASR::GenericProcedure_t* x = ASR::down_cast<ASR::GenericProcedure_t>(sym);
                return instantiate_GenericProcedure(x);
            }
            case (ASR::symbolType::AssociateBlock) : {
                ASR::AssociateBlock_t* x = ASR::down_cast<ASR::AssociateBlock_t>(sym);
                return instantiate_AssociateBlock(x);
            }
            case (ASR::symbolType::Block) : {
                return instantiate_Block(ASR::down_cast<ASR::Block_t>(sym));
            }
            case (ASR::symbolType::TraitConstraint) : {
                return instantiate_TraitConstraint(ASR::down_cast<ASR::TraitConstraint_t>(sym));
            }
            case (ASR::symbolType::TraitAssociatedType) : {
                auto *x = ASR::down_cast<ASR::TraitAssociatedType_t>(sym);
                auto *result = ASR::down_cast<ASR::symbol_t>(ASR::make_TraitAssociatedType_t(
                    al, x->base.base.loc, target_scope, s2c(al, new_sym_name),
                    instantiate_reference(x->m_parameter, x->m_parent_symtab),
                    instantiate_reference(x->m_associated_type, x->m_parent_symtab),
                    instantiate_reference(x->m_type_parameter, x->m_parent_symtab)));
                target_scope->add_symbol(new_sym_name, result);
                return result;
            }
            case (ASR::symbolType::Trait) : {
                return instantiate_Trait(ASR::down_cast<ASR::Trait_t>(sym));
            }
            default: {
                std::string sym_name = ASRUtils::symbol_name(sym);
                throw LCompilersException("Instantiation of " + sym_name
                    + " symbol is not supported");
            };
        }
    }

    // A symbol referenced by a symbol of the instantiated scope `source`: a
    // symbol of `source` itself is instantiated into target_scope, any other
    // is referenced from target_scope, through an import when it is not
    // visible there.
    ASR::symbol_t* instantiate_reference(ASR::symbol_t* s, SymbolTable* source) {
        if (s == nullptr) return nullptr;
        if (ASRUtils::symbol_parent_symtab(s) == source) {
            SymbolInstantiator t(al, template_scope, target_scope, type_subs,
                symbol_subs, ASRUtils::symbol_name(s), s, diagnostics);
            return t.instantiate();
        }
        return ASRUtils::import_nested_symbol(al, s, target_scope);
    }

    // The constraint of a binder of a nested generic: its procedures belong
    // to the same scope and are instantiated there, the trait is referenced.
    ASR::symbol_t* instantiate_TraitConstraint(ASR::TraitConstraint_t* x) {
        SymbolTable* source = x->m_parent_symtab;
        Vec<ASR::trait_requirement_t> requirements;
        requirements.reserve(al, x->n_requirements);
        for (size_t i = 0; i < x->n_requirements; i++) {
            ASR::trait_requirement_t requirement = x->m_requirements[i];
            requirement.m_member = instantiate_reference(requirement.m_member, source);
            requirement.m_procedure = instantiate_reference(requirement.m_procedure, source);
            Vec<ASR::trait_evidence_t> evidence;
            evidence.reserve(al, requirement.n_evidence);
            for (size_t j = 0; j < requirement.n_evidence; j++) {
                ASR::trait_evidence_t record = requirement.m_evidence[j];
                record.m_constraint = instantiate_reference(record.m_constraint, source);
                record.m_implementation = instantiate_reference(record.m_implementation, source);
                evidence.push_back(al, record);
            }
            requirement.m_evidence = evidence.p;
            requirement.n_evidence = evidence.size();
            requirements.push_back(al, requirement);
        }
        Vec<ASR::type_set_requirement_t> intrinsic_requirements;
        intrinsic_requirements.reserve(al, x->n_intrinsic_requirements);
        for (size_t i = 0; i < x->n_intrinsic_requirements; i++) {
            ASR::type_set_requirement_t requirement = x->m_intrinsic_requirements[i];
            requirement.m_procedure = instantiate_reference(requirement.m_procedure, source);
            Vec<ASR::type_set_witness_t> witnesses;
            witnesses.reserve(al, requirement.n_witnesses);
            for (size_t j = 0; j < requirement.n_witnesses; j++) {
                ASR::type_set_witness_t witness = requirement.m_witnesses[j];
                witness.m_member_type = ASRUtils::duplicate_type(al, witness.m_member_type);
                witness.m_procedure = instantiate_reference(witness.m_procedure, source);
                witnesses.push_back(al, witness);
            }
            requirement.m_witnesses = witnesses.p;
            requirement.n_witnesses = witnesses.size();
            intrinsic_requirements.push_back(al, requirement);
        }
        ASR::symbol_t* parameter = instantiate_reference(x->m_parameter, source);
        ASR::symbol_t* trait = instantiate_reference(x->m_trait, source);
        Vec<ASR::trait_same_type_requirement_t> same_types;
        same_types.reserve(al, x->n_same_types);
        for (size_t i = 0; i < x->n_same_types; i++) {
            auto bound = x->m_same_types[i];
            auto type = ASRUtils::substitute_trait_type_argument(
                {bound.m_type, bound.m_type_declaration}, type_subs);
            bound.m_associated_type = instantiate_reference(bound.m_associated_type, source);
            bound.m_type = ASRUtils::duplicate_type(al, type.first);
            bound.m_type_declaration = instantiate_reference(type.second, source);
            same_types.push_back(al, bound);
        }
        if (target_scope->get_symbol(new_sym_name) != nullptr) {
            return target_scope->get_symbol(new_sym_name);
        }
        ASR::symbol_t* result = ASR::down_cast<ASR::symbol_t>(ASR::make_TraitConstraint_t(
            al, x->base.base.loc, target_scope, s2c(al, new_sym_name), parameter, trait,
            requirements.p, requirements.size(), intrinsic_requirements.p,
            intrinsic_requirements.size(), same_types.p, same_types.size()));
        target_scope->add_symbol(new_sym_name, result);
        return result;
    }

    // An inline type set owned by a generic.
    ASR::symbol_t* instantiate_Trait(ASR::Trait_t* x) {
        if (x->n_parents != 0 || x->m_kind != ASR::trait_kindType::IntrinsicTypeSet) {
            throw LCompilersException("Instantiation of trait " + std::string(x->m_name)
                + " is not supported");
        }
        Vec<ASR::ttype_t*> members;
        members.reserve(al, x->n_member_types);
        for (size_t i = 0; i < x->n_member_types; i++) {
            members.push_back(al, ASRUtils::duplicate_type(al, x->m_member_types[i]));
        }
        ASR::symbol_t* result = ASR::down_cast<ASR::symbol_t>(ASR::make_Trait_t(al,
            x->base.base.loc, al.make_new<SymbolTable>(target_scope), s2c(al, new_sym_name),
            nullptr, 0, x->m_access, x->m_kind, members.p, members.size(), nullptr, 0,
            nullptr, 0, x->m_qualified_name));
        target_scope->add_symbol(new_sym_name, result);
        return result;
    }

    // Instantiates the symbols of `symtab` into `new_scope`.
    void instantiate_local_symbols(SymbolTable* symtab) {
        std::vector<std::pair<std::string, ASR::symbol_t*>> instantiation_vector;
        for (auto &sym_pair: symtab->get_scope()) {
            if (is_erased_binder_alias(sym_pair.second, type_subs)) continue;
            // instatiate variables first as they might be used in the
            // instantiation of other symbols like StructMethodDeclaration
            if (ASR::is_a<ASR::Variable_t>(*sym_pair.second)) {
                SymbolInstantiator t(al, template_scope, new_scope, type_subs, symbol_subs,
                    ASRUtils::symbol_name(sym_pair.second), sym_pair.second,
                    diagnostics);
                t.instantiate();
            } else {
                instantiation_vector.push_back(sym_pair);
            }
        }

        // instantiate the rest of the symbols
        for (auto &sym_pair: instantiation_vector) {
            SymbolInstantiator t(al, template_scope, new_scope, type_subs, symbol_subs,
                ASRUtils::symbol_name(sym_pair.second), sym_pair.second,
                diagnostics);
            t.instantiate();
        }
    }

    ASR::symbol_t* instantiate_Function(ASR::Function_t* x) {
        dependencies.clear(al);
        new_scope = al.make_new<SymbolTable>(target_scope);
        // Erased trait parameters travel with trailing descriptor dummies,
        // which the declarations of class(P) objects name (E10). For a method
        // of an erased generic derived type, the descriptors live on `self`
        // and are loaded into local descriptor variables at function entry so
        // the method's signature stays compatible with its trait contract.
        ASR::symbol_t *func_owner = ASRUtils::get_asr_owner(&x->base);
        bool generic_type_method = func_owner && ASR::is_a<ASR::Template_t>(*func_owner) &&
            ASRUtils::generic_type_definition(*ASR::down_cast<ASR::Template_t>(func_owner)) != nullptr;
        std::vector<ASR::symbol_t*> descriptors;
        for (auto &binder : erased_descriptor_binders(&x->base, type_subs)) {
            std::string name = trait_descriptor_dummy_name(binder);
            // A nested interface instantiated inside an erased procedure sees
            // its enclosing procedure's descriptor dummies and does not take
            // extra descriptor arguments of its own.
            if (ASRUtils::get_FunctionType(x)->m_deftype == ASR::deftypeType::Interface &&
                    target_scope->resolve_symbol(name)) continue;
            ASR::intentType desc_intent = generic_type_method
                ? ASR::intentType::Local : ASR::intentType::In;
            ASR::symbol_t *dummy = ASR::down_cast<ASR::symbol_t>(
                ASRUtils::make_Variable_t_util(al, x->base.base.loc, new_scope,
                    s2c(al, name), nullptr, 0, desc_intent, nullptr, nullptr,
                    ASR::storage_typeType::Default, ASRUtils::TYPE(
                        ASR::make_TraitDescriptorType_t(al, x->base.base.loc,
                            s2c(al, binder))), nullptr, ASR::abiType::Source,
                    ASR::accessType::Private, ASR::presenceType::Required, false));
            new_scope->add_symbol(name, dummy);
            if (!generic_type_method) {
                descriptors.push_back(dummy);
            }
        }
        instantiate_local_symbols(x->m_symtab);
        // `procedure(ctor0{U})` with `P :: U` erases `type(U)` to class(*).
        // That result is only the interface's signature. A polymorphic
        // result needs allocatable storage, which a bare class(*) has not.
        if (x->m_return_var && ASRUtils::get_FunctionType(x)->m_deftype ==
                ASR::deftypeType::Interface) {
            std::string result_name = ASRUtils::symbol_name(ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::Var_t>(x->m_return_var)->m_v));
            ASR::symbol_t *result = new_scope->get_symbol(result_name);
            if (result && ASR::is_a<ASR::Variable_t>(*result)) {
                auto *variable = ASR::down_cast<ASR::Variable_t>(result);
                if (variable->m_type && !ASRUtils::is_allocatable(variable->m_type) &&
                        ASRUtils::is_unlimited_polymorphic_type(variable->m_type)) {
                    variable->m_type = ASRUtils::TYPE(ASR::make_Allocatable_t(al,
                        variable->m_type->base.loc, variable->m_type));
                } else if (variable->m_type &&
                        ASR::is_a<ASR::TraitObjectType_t>(*variable->m_type)) {
                    auto *contract = ASR::down_cast<ASR::TraitObjectType_t>(
                        variable->m_type)->m_contract;
                    if (ASRUtils::trait_parameter_binder(contract) ||
                            ASRUtils::trait_descriptor_variable(contract)) {
                        variable->m_type = ASRUtils::TYPE(ASR::make_Allocatable_t(al,
                            variable->m_type->base.loc, variable->m_type));
                    }
                }
            }
        }

        Vec<ASR::expr_t*> args;
        args.reserve(al, x->n_args);
        ASR::expr_t *new_return_var_ref = nullptr;
        SetChar deps_vec;
        deps_vec.reserve(al, dependencies.size());

        for (size_t i=0; i<x->n_args; i++) {
            ASR::expr_t *new_arg = duplicate_expr(x->m_args[i]);
            args.push_back(al, new_arg);
        }

        if (x->m_return_var != nullptr) {
            new_return_var_ref = duplicate_expr(x->m_return_var);
        }

        for( size_t i = 0; i < dependencies.size(); i++ ) {
            char* dep = dependencies[i];
            deps_vec.push_back(al, dep);
        }

        ASR::asr_t *result = ASRUtils::make_Function_t_util(
            al, x->base.base.loc, new_scope, s2c(al, new_sym_name),
            deps_vec.p, deps_vec.size(), args.p, args.size(),
            nullptr, 0, new_return_var_ref,
            ASRUtils::get_FunctionType(x)->m_abi, x->m_access,
            ASRUtils::get_FunctionType(x)->m_deftype, ASRUtils::get_FunctionType(x)->m_bindc_name,
            ASRUtils::get_FunctionType(x)->m_elemental, ASRUtils::get_FunctionType(x)->m_pure,
            ASRUtils::get_FunctionType(x)->m_module, ASRUtils::get_FunctionType(x)->m_inline,
            ASRUtils::get_FunctionType(x)->m_static, ASRUtils::get_FunctionType(x)->m_restrictions,
            ASRUtils::get_FunctionType(x)->n_restrictions,
            ASRUtils::get_FunctionType(x)->m_is_restriction,
            x->m_deterministic, x->m_side_effect_free);

        ASR::symbol_t *f = ASR::down_cast<ASR::symbol_t>(result);
        target_scope->add_symbol(new_sym_name, f);
        symbol_subs[x->m_name] = f;
        ASR::Function_t &instance = *ASR::down_cast<ASR::Function_t>(f);
        // Erased binders travel with trailing dictionary dummies, in binder order.
        auto dictionaries = erased_dictionary_binders(&x->base, type_subs);
        if (!dictionaries.empty()) {
            Vec<ASR::expr_t*> with_dictionaries;
            with_dictionaries.reserve(al, instance.n_args + dictionaries.size());
            for (size_t i = 0; i < instance.n_args; i++) {
                with_dictionaries.push_back(al, instance.m_args[i]);
            }
            for (auto &binder : dictionaries) {
                std::string name = new_scope->get_unique_name("__dictionary_" + binder.first);
                ASR::ttype_t *type = ASRUtils::TYPE(ASR::make_TraitDictionaryType_t(al,
                    x->base.base.loc, ASRUtils::import_type_declaration(al,
                        &binder.second->base, new_scope), s2c(al, binder.first)));
                ASR::symbol_t *dummy = ASR::down_cast<ASR::symbol_t>(
                    ASRUtils::make_Variable_t_util(al, x->base.base.loc, new_scope,
                        s2c(al, name), nullptr, 0, ASR::intentType::In, nullptr, nullptr,
                        ASR::storage_typeType::Default, type, nullptr, ASR::abiType::Source,
                        ASR::accessType::Private, ASR::presenceType::Required, false));
                new_scope->add_symbol(name, dummy);
                with_dictionaries.push_back(al, ASRUtils::EXPR(
                    ASR::make_Var_t(al, x->base.base.loc, dummy)));
            }
            instance.m_args = with_dictionaries.p;
            instance.n_args = with_dictionaries.size();
            instance.m_function_signature = ASRUtils::TYPE(ASRUtils::make_FunctionType_t_util(
                al, instance.base.base.loc, instance.m_args, instance.n_args,
                instance.m_return_var, ASRUtils::get_FunctionType(instance), instance.m_symtab));
        }
        if (!descriptors.empty()) {
            Vec<ASR::expr_t*> with_descriptors;
            with_descriptors.reserve(al, instance.n_args + descriptors.size());
            for (size_t i = 0; i < instance.n_args; i++) {
                with_descriptors.push_back(al, instance.m_args[i]);
            }
            for (auto *dummy : descriptors) {
                with_descriptors.push_back(al, ASRUtils::EXPR(
                    ASR::make_Var_t(al, x->base.base.loc, dummy)));
            }
            instance.m_args = with_descriptors.p;
            instance.n_args = with_descriptors.size();
            instance.m_function_signature = ASRUtils::TYPE(ASRUtils::make_FunctionType_t_util(
                al, instance.base.base.loc, instance.m_args, instance.n_args,
                instance.m_return_var, ASRUtils::get_FunctionType(instance), instance.m_symtab));
        }
        if (ASRUtils::get_FunctionType(instance)->m_pure &&
                ASR::has_trait_lifecycle_effects(instance)) {
            report_error("this instantiation adds runtime trait component lifecycle "
                "effects, which are not allowed inside a pure procedure", x->base.base.loc);
        }
        retain_trait_lifecycle_effects(instance);

        return f;
    }

    // The interface of a `procedure(iface) ::` entity in the instantiation.
    // A deferred interface of the template stands for its argument, and an
    // interface declared next to the entity, in a procedure of the template
    // enclosing it, or in the template's specification part for its copy
    // there. Any other interface is the same one, which make_Variable_t_util
    // imports into the new scope when it is not visible from there.
    ASR::symbol_t* instantiate_interface(ASR::Variable_t* x) {
        ASR::symbol_t* iface = x->m_type_declaration;
        if (iface == nullptr) {
            return nullptr;
        }
        ASR::symbol_t* definition = ASRUtils::symbol_get_past_external(iface);
        std::string name = ASRUtils::symbol_name(definition);
        ASR::symbol_t* owner = ASRUtils::get_asr_owner(definition);
        if (owner != nullptr && ASR::is_a<ASR::Template_t>(*owner)
                && symbol_subs.find(name) != symbol_subs.end()) {
            return symbol_subs[name];
        }
        SymbolTable* iface_scope = ASRUtils::symbol_parent_symtab(iface);
        for (SymbolTable* s = x->m_parent_symtab; s != nullptr; s = s->parent) {
            if (s == iface_scope) {
                // Variables are instantiated before the other symbols of
                // their scope, and a derived type or an internal procedure
                // can be instantiated before the other symbols of its host,
                // so the copy of the interface may not exist yet.
                SymbolInstantiator t(al, template_scope,
                    corresponding_target_scope(iface_scope), type_subs,
                    symbol_subs, ASRUtils::symbol_name(iface), iface,
                    diagnostics);
                return t.instantiate();
            }
            if (is_template_scope(s) || is_template_scope(s->parent)) {
                break;
            }
        }
        if (owner != nullptr && ASR::is_a<ASR::Template_t>(*owner)
                && ASR::is_a<ASR::Function_t>(*definition)) {
            // Not instantiated yet, e.g. not named by the ONLY list: instantiate
            // it in the corresponding scope, like a derived type the entity
            // uses (see substitute_type). When the enclosing procedure carries
            // erased trait-parameter descriptors, nest the interface inside
            // that procedure so its erased types can name those descriptors.
            SymbolTable* scope = corresponding_target_scope(
                ASRUtils::symbol_parent_symtab(definition));
            for (const auto &entry : type_subs) {
                if (entry.second.first && ASR::is_a<ASR::TraitDescriptorType_t>(
                        *entry.second.first)) {
                    scope = target_scope;
                    break;
                }
            }
            std::string new_name = scope->get_unique_name("__asr_" + name, false);
            SymbolInstantiator t(al, template_scope, scope, type_subs, symbol_subs,
                new_name, definition, diagnostics);
            return t.instantiate();
        }
        return iface;
    }

    // The body is instantiated with the body of the enclosing procedure.
    ASR::symbol_t* instantiate_AssociateBlock(ASR::AssociateBlock_t* x) {
        new_scope = al.make_new<SymbolTable>(target_scope);
        instantiate_local_symbols(x->m_symtab);
        ASR::symbol_t* b = ASR::down_cast<ASR::symbol_t>(ASR::make_AssociateBlock_t(
            al, x->base.base.loc, new_scope, s2c(al, new_sym_name), nullptr, 0));
        target_scope->add_symbol(new_sym_name, b);
        return b;
    }

    ASR::symbol_t* instantiate_Block(ASR::Block_t* x) {
        new_scope = al.make_new<SymbolTable>(target_scope);
        instantiate_local_symbols(x->m_symtab);
        ASR::symbol_t* b = ASR::down_cast<ASR::symbol_t>(ASR::make_Block_t(
            al, x->base.base.loc, new_scope, s2c(al, new_sym_name), nullptr, 0));
        target_scope->add_symbol(new_sym_name, b);
        return b;
    }

    ASR::symbol_t* instantiate_Variable(ASR::Variable_t* x) {
        ASR::expr_t* var_expr = ASRUtils::EXPR(ASR::make_Var_t(al, x->base.base.loc, &x->base));
        ASR::ttype_t *new_type = substitute_type(var_expr, x->m_type);
        new_type = fix_substituted_array_physical_type(x, new_type);
        new_type = fix_substituted_string_type(x, new_type);
        new_type = fix_substituted_trait_type(x, new_type);

        ASR::symbol_t* type_decl = nullptr;
        if (!ASR::is_a<ASR::TypeParameter_t>(*ASRUtils::extract_type(x->m_type))
            && ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(new_type))) {
            ASR::symbol_t* struct_sym = ASRUtils::symbol_get_past_external(
                ASRUtils::get_struct_sym_from_struct_expr(var_expr));
            std::string struct_name = ASRUtils::symbol_name(struct_sym);
            if (is_procedure_local_type(struct_sym)) {
                type_decl = instantiate_local_type(struct_sym);
            } else if (symbol_subs.find(struct_name) != symbol_subs.end()) {
               type_decl = symbol_subs[struct_name];
            } else {
                type_decl = x->m_type_declaration;
            }
        } else if (ASR::is_a<ASR::TypeParameter_t>(*ASRUtils::extract_type(x->m_type))
                   && ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(new_type))) {
            ASR::TypeParameter_t* param = ASR::down_cast<ASR::TypeParameter_t>(ASRUtils::extract_type(x->m_type));
            type_decl = type_subs[param->m_param].second;
        } else if (ASR::is_a<ASR::FunctionType_t>(*ASRUtils::type_get_past_pointer(new_type))) {
            type_decl = instantiate_interface(x);
            // The procedure type is that of the interface, as for
            // `procedure(iface) ::` outside a template, so it refers to the
            // instantiated types rather than to the template's parameters.
            ASR::symbol_t* iface = type_decl
                ? ASRUtils::symbol_get_past_external(type_decl) : nullptr;
            if (iface && ASR::is_a<ASR::Function_t>(*iface)) {
                new_type = ASR::down_cast<ASR::Function_t>(iface)->m_function_signature;
                if (ASR::is_a<ASR::Pointer_t>(*x->m_type)) {
                    new_type = ASRUtils::make_Pointer_t_util(al,
                        x->m_type->base.loc, new_type);
                }
            }
        }

        // A component's type and interface are named from the scope that
        // hosts its derived type, as outside a template; the type's own scope
        // holds only its components and bound procedures. If they are not
        // visible there, e.g. from a main program that does not use them,
        // import them under names that cannot clash with the host's entities
        // (an unlimited polymorphic type is synthesized there instead). A
        // template, such as the instance of a nested template, holds only the
        // instances of its own entities, so its host is used instead.
        ASR::symbol_t* owner = ASRUtils::get_asr_owner(&x->base);
        if (owner != nullptr && ASR::is_a<ASR::Struct_t>(*owner)
                && target_scope->parent != nullptr) {
            SymbolTable* host_scope = target_scope->parent;
            // A scope being instantiated has no owner yet; it is a template
            // if the scope it instantiates is one.
            SymbolTable* source_host_scope = ASRUtils::symbol_parent_symtab(owner);
            while (host_scope->parent != nullptr && is_template_scope(
                    host_scope->asr_owner != nullptr ? host_scope : source_host_scope)) {
                host_scope = host_scope->parent;
                source_host_scope = source_host_scope != nullptr
                    ? source_host_scope->parent : nullptr;
            }
            bool nested_in_struct = type_decl != nullptr &&
                ASRUtils::symbol_parent_symtab(type_decl) == target_scope;
            if (!nested_in_struct) {
                if (type_decl != nullptr
                        && ASRUtils::is_unlimited_polymorphic_type(type_decl)) {
                    type_decl = ASRUtils::import_type_declaration(al, type_decl,
                        host_scope);
                } else if (type_decl != nullptr) {
                    type_decl = ASRUtils::import_symbol(al, type_decl, host_scope,
                        ASR::accessType::Private, "1_");
                }
                new_type = ASRUtils::import_procedure_type(al, new_type, host_scope);
            }
        }

        // The initializer can refer to the variable itself, e.g. the mold of
        // `=> null()`, so the variable is added before it is instantiated.
        ASR::symbol_t* s = ASR::down_cast<ASR::symbol_t>(ASRUtils::make_Variable_t_util(al,
            x->base.base.loc, target_scope, s2c(al, new_sym_name), nullptr, 0,
            x->m_intent, nullptr, nullptr, x->m_storage,
            new_type, type_decl, x->m_abi, x->m_access, x->m_presence, x->m_value_attr,
            x->m_target_attr, x->m_contiguous_attr, x->m_bindc_name, x->m_is_volatile,
            x->m_is_asynchronous, x->m_is_protected, x->m_pass_attr, x->m_self_argument,
            nullptr, 0, nullptr, ASRUtils::duplicate_ignore_tkr(al, x->m_ignore_tkr)));
        target_scope->add_symbol(new_sym_name, s);

        // The initializer of a named constant may refer to the template's
        // deferred constants, so it goes through the same substitution as
        // the type; its compile-time value is then taken from the result.
        // An initializer that uses a deferred constant has no value in the
        // template, and gets one here once the constant is substituted.
        size_t n_diagnostics = diagnostics ? diagnostics->diagnostics.size() : 0;
        ASR::expr_t *new_symbolic_value = duplicate_expr(x->m_symbolic_value);
        ASR::expr_t *new_value = duplicate_expr(x->m_value);
        ASR::expr_t *new_array = broadcast_initializer(new_symbolic_value, new_type);
        if (new_array) {
            new_symbolic_value = new_array;
            new_value = new_array;
        }
        // A component default initializer that uses a deferred constant,
        // e.g. `integer :: b = n*2`, also has a value in the instantiation.
        bool is_component_default = ASRUtils::get_asr_owner(&x->base) != nullptr
            && ASR::is_a<ASR::Struct_t>(*ASRUtils::get_asr_owner(&x->base))
            && ASRUtils::reads_valueless_parameter(x->m_symbolic_value);
        if (new_value == nullptr && new_symbolic_value
                && (x->m_storage == ASR::storage_typeType::Parameter
                    || is_component_default)) {
            new_value = ASRUtils::expr_value(new_symbolic_value);
            // An initializer that still uses a deferred constant, of a
            // nested template in its copy or of an enclosing template that
            // is an argument of this instantiation, gets its value only when
            // that template is instantiated.
            if (diagnostics && diagnostics->diagnostics.size() == n_diagnostics
                    && !ASRUtils::is_value_constant(new_value)
                    && !ASRUtils::reads_valueless_parameter(new_symbolic_value)) {
                // The semantics accept only initializers that the operations
                // above evaluate, so this is not expected; report it rather
                // than leave the initializer without a value.
                diagnostics->add(diag::Diagnostic(
                    "initialization of "
                    + std::string(is_component_default ? "component" : "named constant")
                    + " `" + std::string(x->m_name)
                    + "` does not reduce to a compile time constant in this"
                    " instantiation",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {x->m_symbolic_value->base.loc})}));
            }
        }
        if (new_value && ASRUtils::expr_value(new_value)) {
            new_value = ASRUtils::expr_value(new_value);
        }
        // A character length that uses a deferred constant is known only
        // now, so the value is padded or truncated to it here, as the
        // semantics do for `character(len=3), parameter :: c = 'abcdef'`.
        int64_t new_len = 0;
        if (new_value && ASRUtils::is_character(*new_type)
                && ASRUtils::is_character(*ASRUtils::expr_type(new_value))
                && ASRUtils::get_string_type(new_type)->m_len
                && ASRUtils::extract_value(ASRUtils::expr_value(
                    ASRUtils::get_string_type(new_type)->m_len), new_len)) {
            ASR::expr_t* adjusted = ASRUtils::conform_character_constant_length(
                new_value, new_len, new_value->base.loc, al);
            if (adjusted) {
                new_value = adjusted;
            }
        }

        SetChar variable_dependencies_vec;
        variable_dependencies_vec.reserve(al, 1);
        ASRUtils::collect_variable_dependencies(al, variable_dependencies_vec, new_type,
            new_symbolic_value, new_value, x->m_name);

        ASR::Variable_t* v = ASR::down_cast<ASR::Variable_t>(s);
        v->m_symbolic_value = new_symbolic_value;
        v->m_value = new_value;
        v->m_dependencies = variable_dependencies_vec.p;
        v->n_dependencies = variable_dependencies_vec.size();

        return s;
    }

    // The frontend broadcasts a scalar initializer of an array whose extents
    // or value depend on a deferred constant, e.g. `integer :: b(n) = 1`.
    // In the instantiation it is the array constant of type `type`, as the
    // frontend makes it for the same declaration outside a template.
    ASR::expr_t* broadcast_initializer(ASR::expr_t* init, ASR::ttype_t* type) {
        if (init == nullptr || !ASR::is_a<ASR::ArrayBroadcast_t>(*init)) {
            return nullptr;
        }
        ASR::expr_t* element = ASRUtils::expr_value(
            ASR::down_cast<ASR::ArrayBroadcast_t>(init)->m_array);
        if (element == nullptr || ASRUtils::is_array(ASRUtils::expr_type(element))
                || ASRUtils::is_struct(*ASRUtils::expr_type(element))) {
            return nullptr;
        }
        return ASRUtils::broadcast_scalar_constant_to_array(al,
            init->base.loc, element, type);
    }

    // Substituting a deferred constant can turn an expression of the
    // template, which had no compile-time value, into a constant expression
    // of the instantiation, e.g. `n*2` with `n` bound to 3. The operations
    // below evaluate it with the same functions as the frontend, so that named
    // constants initialized with it get a compile-time value.

    void report_error(const std::string &message, const Location &loc) {
        if (diagnostics) {
            diagnostics->add(diag::Diagnostic(message, diag::Level::Error,
                diag::Stage::Semantic, {diag::Label("", {loc})}));
        }
    }

    // The compile-time value of the scalar `left op right`, or nullptr.
    ASR::expr_t* fold_binop(ASR::expr_t* left, ASR::binopType op,
            ASR::expr_t* right, ASR::ttype_t* type, const Location &loc) {
        ASR::expr_t* left_value = ASRUtils::expr_value(left);
        ASR::expr_t* right_value = ASRUtils::expr_value(right);
        if (left_value == nullptr || right_value == nullptr
                || ASRUtils::is_array(type)) {
            return nullptr;
        }
        bool division_by_zero = false;
        ASR::expr_t* value = ASRUtils::fold_binop_constants(al, left_value,
            right_value, op, loc, type, division_by_zero);
        if (division_by_zero) {
            report_error("Division by zero", loc);
        }
        return value;
    }

    ASR::asr_t* duplicate_IntegerBinOp(ASR::IntegerBinOp_t* x) {
        ASR::expr_t* left = duplicate_expr(x->m_left);
        ASR::expr_t* right = duplicate_expr(x->m_right);
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        if (value == nullptr) {
            value = fold_binop(left, x->m_op, right, type, x->base.base.loc);
        }
        return ASR::make_IntegerBinOp_t(al, x->base.base.loc, left, x->m_op,
            right, type, value);
    }

    ASR::asr_t* duplicate_RealBinOp(ASR::RealBinOp_t* x) {
        ASR::expr_t* left = duplicate_expr(x->m_left);
        ASR::expr_t* right = duplicate_expr(x->m_right);
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        if (value == nullptr) {
            value = fold_binop(left, x->m_op, right, type, x->base.base.loc);
        }
        return ASR::make_RealBinOp_t(al, x->base.base.loc, left, x->m_op,
            right, type, value);
    }

    // The frontend negates a scalar integer or real constant in place (in
    // `visit_UnaryOp`); this is the same, for the kinds whose value is stored
    // in `m_n` or `m_r` (the semantics reject real(10) and real(16) here).
    ASR::asr_t* duplicate_IntegerUnaryMinus(ASR::IntegerUnaryMinus_t* x) {
        ASR::expr_t* arg = duplicate_expr(x->m_arg);
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        ASR::expr_t* arg_value = ASRUtils::expr_value(arg);
        if (value == nullptr && arg_value
                && ASR::is_a<ASR::IntegerConstant_t>(*arg_value)) {
            if (ASRUtils::extract_kind_from_ttype_t(type) == 16) {
                value = ASRUtils::make_IntegerConstant_i16(al, x->base.base.loc,
                    lf_i128_neg(ASRUtils::extract_int128_value(arg_value)), type);
            } else {
                value = ASRUtils::EXPR(ASR::make_IntegerConstant_t(al,
                    x->base.base.loc,
                    -ASR::down_cast<ASR::IntegerConstant_t>(arg_value)->m_n, type));
            }
        }
        return ASR::make_IntegerUnaryMinus_t(al, x->base.base.loc, arg, type,
            value);
    }

    ASR::asr_t* duplicate_RealUnaryMinus(ASR::RealUnaryMinus_t* x) {
        ASR::expr_t* arg = duplicate_expr(x->m_arg);
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        ASR::expr_t* arg_value = ASRUtils::expr_value(arg);
        int kind = ASRUtils::extract_kind_from_ttype_t(type);
        if (value == nullptr && arg_value && kind != 10 && kind != 16
                && ASR::is_a<ASR::RealConstant_t>(*arg_value)) {
            value = ASRUtils::EXPR(ASR::make_RealConstant_t(al,
                x->base.base.loc,
                -ASR::down_cast<ASR::RealConstant_t>(arg_value)->m_r, type));
        }
        return ASR::make_RealUnaryMinus_t(al, x->base.base.loc, arg, type,
            value);
    }

    // The compile-time value of the scalar comparison `left op right`.
    ASR::expr_t* fold_compare(ASR::expr_t* left, ASR::cmpopType op,
            ASR::expr_t* right, ASR::ttype_t* type, const Location &loc) {
        ASR::expr_t* left_value = ASRUtils::expr_value(left);
        ASR::expr_t* right_value = ASRUtils::expr_value(right);
        if (left_value == nullptr || right_value == nullptr
                || ASRUtils::is_array(type)) {
            return nullptr;
        }
        return ASRUtils::fold_compare_constants(al, left_value, right_value,
            op, loc, type);
    }

    ASR::asr_t* duplicate_IntegerCompare(ASR::IntegerCompare_t* x) {
        ASR::expr_t* left = duplicate_expr(x->m_left);
        ASR::expr_t* right = duplicate_expr(x->m_right);
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        if (value == nullptr) {
            value = fold_compare(left, x->m_op, right, type, x->base.base.loc);
        }
        return ASR::make_IntegerCompare_t(al, x->base.base.loc, left, x->m_op,
            right, type, value);
    }

    ASR::asr_t* duplicate_RealCompare(ASR::RealCompare_t* x) {
        ASR::expr_t* left = duplicate_expr(x->m_left);
        ASR::expr_t* right = duplicate_expr(x->m_right);
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        if (value == nullptr) {
            value = fold_compare(left, x->m_op, right, type, x->base.base.loc);
        }
        return ASR::make_RealCompare_t(al, x->base.base.loc, left, x->m_op,
            right, type, value);
    }

    ASR::asr_t* duplicate_LogicalBinOp(ASR::LogicalBinOp_t* x) {
        ASR::expr_t* left = duplicate_expr(x->m_left);
        ASR::expr_t* right = duplicate_expr(x->m_right);
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        ASR::expr_t* left_value = ASRUtils::expr_value(left);
        ASR::expr_t* right_value = ASRUtils::expr_value(right);
        bool result;
        if (value == nullptr && left_value && right_value
                && ASR::is_a<ASR::LogicalConstant_t>(*left_value)
                && ASR::is_a<ASR::LogicalConstant_t>(*right_value)
                && ASRUtils::fold_logical_binop(x->m_op,
                    ASR::down_cast<ASR::LogicalConstant_t>(left_value)->m_value,
                    ASR::down_cast<ASR::LogicalConstant_t>(right_value)->m_value,
                    result)) {
            value = ASRUtils::EXPR(ASR::make_LogicalConstant_t(al,
                x->base.base.loc, result, type));
        }
        return ASR::make_LogicalBinOp_t(al, x->base.base.loc, left, x->m_op,
            right, type, value);
    }

    ASR::asr_t* duplicate_LogicalNot(ASR::LogicalNot_t* x) {
        ASR::expr_t* arg = duplicate_expr(x->m_arg);
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        ASR::expr_t* arg_value = ASRUtils::expr_value(arg);
        if (value == nullptr && arg_value
                && ASR::is_a<ASR::LogicalConstant_t>(*arg_value)) {
            value = ASRUtils::EXPR(ASR::make_LogicalConstant_t(al,
                x->base.base.loc,
                !ASR::down_cast<ASR::LogicalConstant_t>(arg_value)->m_value,
                type));
        }
        return ASR::make_LogicalNot_t(al, x->base.base.loc, arg, type, value);
    }

    // A conversion of a deferred constant, e.g. `real(n)`.
    ASR::asr_t* duplicate_Cast(ASR::Cast_t* x) {
        ASR::expr_t* arg = duplicate_expr(x->m_arg);
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        ASR::expr_t* dest = duplicate_expr(x->m_dest);
        ASR::expr_t* arg_value = ASRUtils::expr_value(arg);
        if (value == nullptr && arg_value && !ASRUtils::is_array(type)
                && (ASR::is_a<ASR::IntegerConstant_t>(*arg_value)
                    || ASR::is_a<ASR::RealConstant_t>(*arg_value))) {
            value = ASRUtils::expr_value(ASRUtils::EXPR(
                ASRUtils::make_Cast_t_value(al, x->base.base.loc, arg,
                    x->m_kind, type)));
        }
        return ASR::make_Cast_t(al, x->base.base.loc, arg, x->m_kind, type,
            value, dest);
    }

    // The compile-time value of an intrinsic whose arguments `args` are all
    // constants, computed by the intrinsic's evaluation function `eval`;
    // nullptr if an argument has no compile-time value, or if `eval` reports
    // an error, which is passed on.
    ASR::expr_t* eval_intrinsic(ASRUtils::eval_intrinsic_function eval,
            Vec<ASR::expr_t*> &args, ASR::ttype_t* type, const Location &loc) {
        Vec<ASR::expr_t*> arg_values;
        arg_values.reserve(al, args.size());
        for (size_t i = 0; i < args.size(); i++) {
            // An array argument is passed through a change of its physical
            // type, which carries no value of its own.
            arg_values.push_back(al, args[i]
                ? ASRUtils::get_past_array_physical_cast(args[i]) : nullptr);
        }
        if (eval == nullptr || !ASRUtils::all_args_evaluated(arg_values, true)) {
            return nullptr;
        }
        for (size_t i = 0; i < arg_values.size(); i++) {
            if (arg_values[i]) {
                arg_values.p[i] = ASRUtils::expr_value(arg_values[i]);
            }
        }
        diag::Diagnostics eval_diagnostics;
        ASR::expr_t* value = eval(al, loc, type, arg_values, eval_diagnostics);
        if (eval_diagnostics.has_error()) {
            value = nullptr;
            if (diagnostics) {
                for (auto &d: eval_diagnostics.diagnostics) {
                    diagnostics->diagnostics.push_back(d);
                }
            }
        }
        return value;
    }

    // An intrinsic of a deferred constant, e.g. `abs(-n)` or `sin(real(n))`,
    // evaluated by the intrinsic's own evaluation function.
    ASR::asr_t* duplicate_IntrinsicElementalFunction(
            ASR::IntrinsicElementalFunction_t* x) {
        Vec<ASR::expr_t*> args;
        args.reserve(al, x->n_args);
        for (size_t i = 0; i < x->n_args; i++) {
            args.push_back(al, duplicate_expr(x->m_args[i]));
        }
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        if (ASR::asr_t* rebuilt = rebuild_concrete_intrinsic_elemental(al, x, args, type)) {
            return rebuilt;
        }
        ASR::expr_t* value = duplicate_expr(x->m_value);
        // `eval_Mod` divides an integer by the second argument unchecked,
        // while `eval_Modulo` reports a zero second argument itself.
        int64_t divisor = -1;
        if (value == nullptr
                && x->m_intrinsic_id == static_cast<int64_t>(
                    ASRUtils::IntrinsicElementalFunctions::Mod)
                && ASRUtils::all_args_evaluated(args)
                && ASRUtils::extract_value(ASRUtils::expr_value(args[1]), divisor)
                && divisor == 0) {
            report_error("Second argument of mod cannot be 0",
                x->base.base.loc);
        } else if (value == nullptr) {
            value = eval_intrinsic(
                ASRUtils::IntrinsicElementalFunctionRegistry::get_eval_function(
                    x->m_intrinsic_id), args, type, x->base.base.loc);
        }
        return ASRUtils::make_IntrinsicElementalFunction_t_util(al,
            x->base.base.loc, x->m_intrinsic_id, args.p, args.size(),
            x->m_overload_id, type, value);
    }

    // An element of a named constant array of the template, such as
    // `arr(2)` with `arr = [n, 2*n]`, has a value once the array has one.
    ASR::asr_t* duplicate_ArrayItem(ASR::ArrayItem_t* x) {
        ASR::asr_t* item = BaseExprStmtDuplicator<SymbolInstantiator>::duplicate_ArrayItem(x);
        ASR::ArrayItem_t* new_item = ASR::down_cast2<ASR::ArrayItem_t>(item);
        if (new_item->m_value == nullptr) {
            new_item->m_value = ASRUtils::fold_ArrayItem_value(al,
                new_item->m_v, new_item->m_args, new_item->n_args);
            if (new_item->m_value == nullptr) {
                report_out_of_bounds_index(new_item);
            }
        }
        return item;
    }

    // A subscript of a named constant array that becomes constant only in
    // the instantiation, e.g. `arr(n)`, may be out of bounds; report it like
    // the frontend does for a constant subscript.
    void report_out_of_bounds_index(ASR::ArrayItem_t* x) {
        ASR::expr_t* array_value = ASRUtils::expr_value(x->m_v);
        if (array_value == nullptr
                || !ASR::is_a<ASR::ArrayConstant_t>(*array_value)) {
            return;
        }
        ASR::dimension_t* dims = nullptr;
        size_t n_dims = ASRUtils::extract_dimensions_from_ttype(
            ASRUtils::expr_type(x->m_v), dims);
        for (size_t i = 0; i < std::min(n_dims, x->n_args); i++) {
            int64_t idx = 0, lb = 1, len = 0;
            if (x->m_args[i].m_left != nullptr || x->m_args[i].m_step != nullptr
                    || x->m_args[i].m_right == nullptr
                    || !ASRUtils::extract_value(
                        ASRUtils::expr_value(x->m_args[i].m_right), idx)
                    || (dims[i].m_start != nullptr && !ASRUtils::extract_value(
                        ASRUtils::expr_value(dims[i].m_start), lb))
                    || dims[i].m_length == nullptr
                    || !ASRUtils::extract_value(
                        ASRUtils::expr_value(dims[i].m_length), len)) {
                continue;
            }
            if (idx < lb || idx > lb + len - 1) {
                report_error("Array index " + std::to_string(idx)
                    + " is out of bounds (" + std::to_string(lb) + " to "
                    + std::to_string(lb + len - 1) + ") in dimension "
                    + std::to_string(i + 1), x->base.base.loc);
                return;
            }
        }
    }

    // An array constructor of a deferred constant, e.g. `[n, 2*n]`, becomes
    // an array constant once its elements are.
    ASR::asr_t* duplicate_ArrayConstructor(ASR::ArrayConstructor_t* x) {
        Vec<ASR::expr_t*> args;
        args.reserve(al, x->n_args);
        for (size_t i = 0; i < x->n_args; i++) {
            args.push_back(al, duplicate_expr(x->m_args[i]));
        }
        return ASRUtils::make_ArrayConstructor_t_util(al, x->base.base.loc,
            args.p, args.size(), duplicate_ttype(x->m_type),
            x->m_storage_format, duplicate_expr(x->m_struct_var));
    }

    // A transformational intrinsic of a deferred constant, e.g.
    // `sum([n, n])`, evaluated by the intrinsic's own evaluation function.
    ASR::asr_t* duplicate_IntrinsicArrayFunction(
            ASR::IntrinsicArrayFunction_t* x) {
        Vec<ASR::expr_t*> args;
        args.reserve(al, x->n_args);
        for (size_t i = 0; i < x->n_args; i++) {
            args.push_back(al, duplicate_expr(x->m_args[i]));
        }
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        if (value == nullptr) {
            value = eval_intrinsic(
                ASRUtils::IntrinsicArrayFunctionRegistry::get_eval_function(
                    x->m_arr_intrinsic_id), args, type, x->base.base.loc);
        }
        return ASRUtils::make_IntrinsicArrayFunction_t_util(al,
            x->base.base.loc, x->m_arr_intrinsic_id, args.p, args.size(),
            x->m_overload_id, type, value);
    }

    // An explicit-shape array whose bounds depend on a deferred named
    // constant is a PointerArray inside the template, since the bounds are
    // unknown there. Once the constant is substituted the bounds are known,
    // so a non-dummy array (a local or a struct member) must become a
    // FixedSizeArray with constant bounds, exactly as the same declaration
    // is represented outside a template. Otherwise a struct member would be
    // an uninitialized pointer instead of inline storage.
    // Character arrays are left alone: outside a template the same
    // declaration is a PointerArray too, so keeping it matches the
    // non-template representation.
    ASR::ttype_t* fix_substituted_array_physical_type(ASR::Variable_t* x,
            ASR::ttype_t* type) {
        if (!ASR::is_a<ASR::Array_t>(*type) || ASRUtils::is_arg_dummy(x->m_intent)) {
            return type;
        }
        ASR::Array_t* a = ASR::down_cast<ASR::Array_t>(type);
        if (a->m_physical_type != ASR::array_physical_typeType::PointerArray
                || ASRUtils::is_character(*a->m_type)
                || !ASRUtils::is_fixed_size_array(a->m_dims, a->n_dims)) {
            return type;
        }
        Vec<ASR::dimension_t> new_dims;
        new_dims.reserve(al, a->n_dims);
        for (size_t i = 0; i < a->n_dims; i++) {
            ASR::dimension_t dim = a->m_dims[i];
            if (dim.m_start && ASRUtils::expr_value(dim.m_start)) {
                dim.m_start = ASRUtils::expr_value(dim.m_start);
            }
            dim.m_length = ASRUtils::expr_value(dim.m_length);
            new_dims.push_back(al, dim);
        }
        return ASRUtils::make_Array_t_util(al, type->base.loc, a->m_type,
            new_dims.p, new_dims.size(), ASR::abiType::Source, false,
            ASR::array_physical_typeType::FixedSizeArray, true);
    }

    ASR::ttype_t* fix_substituted_string_type(ASR::Variable_t* x,
            ASR::ttype_t* type) {
        if (!type || !ASRUtils::is_character(*type)) {
            return type;
        }
        ASR::String_t *str = ASR::down_cast<ASR::String_t>(ASRUtils::extract_type(type));
        if (str->m_len_kind != ASR::string_length_kindType::DeferredLength &&
                str->m_len_kind != ASR::string_length_kindType::ExistentialLength) {
            return type;
        }
        bool is_alloc = ASRUtils::is_allocatable(type);
        bool is_ptr = ASRUtils::is_pointer(type);
        bool is_arr = ASRUtils::is_array(type);
        if (!is_arr) {
            if (ASRUtils::is_arg_dummy(x->m_intent) &&
                    x->m_intent == ASR::intentType::In && !is_alloc && !is_ptr) {
                return ASRUtils::TYPE(ASR::make_String_t(al, type->base.loc,
                    str->m_kind, nullptr,
                    ASR::string_length_kindType::AssumedLength,
                    ASR::string_physical_typeType::DescriptorString));
            }
            if (str->m_len_kind == ASR::string_length_kindType::ExistentialLength ||
                    (str->m_len_kind == ASR::string_length_kindType::DeferredLength &&
                     !is_alloc && !is_ptr)) {
                ASR::ttype_t *deferred = ASRUtils::TYPE(ASR::make_String_t(al,
                    type->base.loc, str->m_kind, nullptr,
                    ASR::string_length_kindType::DeferredLength,
                    ASR::string_physical_typeType::DescriptorString));
                if (is_ptr) {
                    return ASRUtils::TYPE(ASR::make_Pointer_t(al, type->base.loc, deferred));
                }
                return ASRUtils::TYPE(ASR::make_Allocatable_t(al, type->base.loc, deferred));
            }
            return type;
        }
        ASR::Array_t *arr = ASR::down_cast<ASR::Array_t>(
            ASRUtils::type_get_past_allocatable(ASRUtils::type_get_past_pointer(type)));
        if (str->m_len_kind == ASR::string_length_kindType::DeferredLength &&
                ASRUtils::is_arg_dummy(x->m_intent) &&
                x->m_intent == ASR::intentType::In && !is_alloc && !is_ptr) {
            ASR::ttype_t *assumed = ASRUtils::TYPE(ASR::make_String_t(al,
                str->base.base.loc, str->m_kind, nullptr,
                ASR::string_length_kindType::AssumedLength,
                ASR::string_physical_typeType::DescriptorString));
            return ASRUtils::make_Array_t_util(al, arr->base.base.loc, assumed,
                arr->m_dims, arr->n_dims, ASR::abiType::Source, true,
                arr->m_physical_type, true);
        }
        if (str->m_len_kind == ASR::string_length_kindType::ExistentialLength &&
                arr->m_physical_type != ASR::array_physical_typeType::DescriptorArray &&
                arr->m_physical_type != ASR::array_physical_typeType::AssumedRankArray) {
            ASR::ttype_t *new_arr = ASRUtils::make_Array_t_util(al, arr->base.base.loc,
                arr->m_type, arr->m_dims, arr->n_dims, ASR::abiType::Source, true,
                ASR::array_physical_typeType::DescriptorArray, true);
            if (is_ptr) return ASRUtils::TYPE(ASR::make_Pointer_t(al, type->base.loc, new_arr));
            if (is_alloc) return ASRUtils::TYPE(ASR::make_Allocatable_t(al, type->base.loc, new_arr));
            return new_arr;
        }
        return type;
    }

    ASR::ttype_t* fix_substituted_trait_type(ASR::Variable_t* x,
            ASR::ttype_t* type) {
        if (!type || !ASR::is_a<ASR::TypeParameter_t>(
                *ASRUtils::extract_type(x->m_type))) {
            return type;
        }
        ASR::ttype_t *elem = ASRUtils::extract_type(type);
        if (!ASR::is_a<ASR::TraitObjectType_t>(*elem)) {
            return type;
        }
        type = ASRUtils::import_trait_type(al, type, target_scope);
        bool is_alloc = ASRUtils::is_allocatable(type);
        bool is_ptr = ASRUtils::is_pointer(type);
        bool is_arr = ASRUtils::is_array(type);
        if (!is_arr) {
            if (!is_alloc && !is_ptr &&
                    !(ASRUtils::is_arg_dummy(x->m_intent) &&
                      x->m_intent == ASR::intentType::In)) {
                return ASRUtils::TYPE(ASR::make_Allocatable_t(
                    al, type->base.loc, type));
            }
            return type;
        }
        ASR::Array_t *arr = ASR::down_cast<ASR::Array_t>(
            ASRUtils::type_get_past_allocatable(
                ASRUtils::type_get_past_pointer(type)));
        if (arr->m_physical_type != ASR::array_physical_typeType::DescriptorArray &&
                arr->m_physical_type != ASR::array_physical_typeType::AssumedRankArray) {
            ASR::ttype_t *new_arr = ASRUtils::make_Array_t_util(al, arr->base.base.loc,
                arr->m_type, arr->m_dims, arr->n_dims, ASR::abiType::Source, true,
                ASR::array_physical_typeType::DescriptorArray, true);
            if (is_ptr) return ASRUtils::TYPE(ASR::make_Pointer_t(al, type->base.loc, new_arr));
            if (is_alloc) return ASRUtils::TYPE(ASR::make_Allocatable_t(al, type->base.loc, new_arr));
            return new_arr;
        }
        return type;
    }

    // A variable declared in the scope that hosts the template (a module or
    // a main program) is shared storage reached by host association: the
    // instantiation must refer to the original variable, never own a copy
    // of it. Returns nullptr for every variable that is copied, as before:
    // variables owned by the template itself (locals and arguments of its
    // procedures, struct members), named constants, which have no storage
    // to share, and variables of a non-module host that does not enclose
    // the instantiated procedure.
    //
    // The decision depends only on where the variable and the instantiated
    // procedure live, so all host variables of one procedure are either
    // shared or copied together, whether they are reached from its
    // declarations or from its body.
    //
    // Reachability is decided by scope ancestry, not by name lookup: a
    // same-named local at the instantiation site must not capture the
    // reference.
    ASR::symbol_t* reference_host_variable(ASR::Variable_t* x) {
        if (x->m_storage == ASR::storage_typeType::Parameter) {
            return nullptr;
        }
        SymbolTable* host_scope = x->m_parent_symtab;
        ASR::symbol_t* host = nullptr;
        if (host_scope->asr_owner != nullptr
                && ASR::is_a<ASR::symbol_t>(*host_scope->asr_owner)) {
            host = ASR::down_cast<ASR::symbol_t>(host_scope->asr_owner);
        }
        ASR::symbol_t* var_sym = &x->base;
        if (host_scope->parent == nullptr) {
            // The global scope encloses every instantiation.
            return var_sym;
        }
        if (host != nullptr && (ASR::is_a<ASR::Function_t>(*host) ||
                ASR::is_a<ASR::Block_t>(*host) || ASR::is_a<ASR::AssociateBlock_t>(*host))
                && source_scope != nullptr && source_scope != host_scope) {
            // A variable of an enclosing procedure or block, used by host
            // association. The instantiated scopes are nested
            // like the template's, so the host's instantiation is as many
            // levels up from target_scope as host_scope is from source_scope.
            SymbolTable* s = source_scope;
            SymbolTable* new_host_scope = target_scope;
            while (s != nullptr && new_host_scope != nullptr && s != host_scope) {
                s = s->parent;
                new_host_scope = new_host_scope->parent;
            }
            if (s == host_scope && new_host_scope != nullptr) {
                ASR::symbol_t* new_var = new_host_scope->get_symbol(x->m_name);
                if (new_var != nullptr) {
                    return new_var;
                }
                SymbolInstantiator t(al, template_scope, new_host_scope, type_subs, symbol_subs,
                    x->m_name, var_sym, diagnostics);
                return t.instantiate();
            }
        }
        if (host != nullptr && ASR::is_a<ASR::Module_t>(*host)) {
            // Module variables are static storage, reachable from any
            // nesting depth: directly if the module encloses the
            // instantiation, otherwise through an ExternalSymbol.
            for (SymbolTable* s = target_scope; s != nullptr; s = s->parent) {
                if (s == host_scope) {
                    return var_sym;
                }
            }
            // The scope of a derived type holds only its members, so a
            // component default initializer, e.g. `k = n + size(v)`, refers
            // to the variable through the scope that declares the type. The
            // reference is private: it must not be exported by a module
            // that instantiates the template.
            SymbolTable* scope = target_scope;
            while (scope->parent != nullptr && scope->asr_owner != nullptr
                    && ASR::is_a<ASR::symbol_t>(*scope->asr_owner)
                    && ASR::is_a<ASR::Struct_t>(
                        *ASR::down_cast<ASR::symbol_t>(scope->asr_owner))) {
                scope = scope->parent;
            }
            ASR::symbol_t* existing = scope->get_symbol(x->m_name);
            if (existing != nullptr
                    && ASRUtils::symbol_get_past_external(existing) == var_sym) {
                return existing;
            }
            std::string name = existing == nullptr ? std::string(x->m_name)
                : scope->get_unique_name("__asr_" + std::string(x->m_name), false);
            ASR::Module_t* module = ASR::down_cast<ASR::Module_t>(host);
            ASR::symbol_t* e = ASR::down_cast<ASR::symbol_t>(ASR::make_ExternalSymbol_t(
                al, x->base.base.loc, scope, s2c(al, name), var_sym,
                module->m_name, nullptr, 0, x->m_name, ASR::accessType::Private));
            scope->add_symbol(name, e);
            return e;
        }
        // Any other host, e.g. a main program, is reachable by host
        // association if it encloses the instantiated procedure, at any
        // depth (e.g. instantiated inside an internal procedure).
        for (SymbolTable* s = target_scope->parent; s != nullptr; s = s->parent) {
            if (s == host_scope) {
                return var_sym;
            }
        }
        return nullptr;
    }

    ASR::symbol_t* instantiate_Template(ASR::Template_t* x) {
        new_scope = al.make_new<SymbolTable>(target_scope);

        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> nested_type_subs =
            nested_template_type_subs(x, type_subs);

        // duplicate symbol table
        for (auto const &sym_pair: x->m_symtab->get_scope()) {
            // The function of a generic procedure is named like its
            // Template, also when the copy is renamed.
            std::string name = ASRUtils::symbol_name(sym_pair.second);
            if (name == x->m_name && ASR::is_a<ASR::Function_t>(*sym_pair.second)) {
                name = new_sym_name;
            }
            SymbolInstantiator t(al, template_scope, new_scope, nested_type_subs, symbol_subs,
                name, sym_pair.second, diagnostics);
            t.instantiates_own_scope = true;
            t.instantiate();
        }

        SetChar args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            char* arg_i = x->m_args[i];
            args.push_back(al, arg_i);
        }

        // TODO: fill the requires
        Vec<ASR::require_instantiation_t*> m_requires;
        m_requires.reserve(al, x->n_requires);
        for (size_t i=0; i<x->n_requires; i++) {
            m_requires.push_back(al, duplicate_Require(ASR::down_cast<ASR::Require_t>(x->m_requires[i])));
        }

        ASR::asr_t *result = ASR::make_Template_t(al, x->base.base.loc, new_scope,
            s2c(al, new_sym_name), args.p, args.size(), m_requires.p, m_requires.size());

        ASR::symbol_t *t = ASR::down_cast<ASR::symbol_t>(result);
        target_scope->add_symbol(new_sym_name, t);

        return t;
    }

    ASR::symbol_t* instantiate_Struct(ASR::Struct_t* x) {
        new_scope = al.make_new<SymbolTable>(target_scope);

        Vec<char*> data_member_names;
        data_member_names.reserve(al, x->n_members);
        for (size_t i=0; i<x->n_members; i++) {
            data_member_names.push_back(al, x->m_members[i]);
        }

        ASR::expr_t* m_alignment = duplicate_expr(x->m_alignment);

        // A type extending another type of the template extends its instance,
        // and any other parent is named from the scope of the instance, under
        // a name that cannot clash with that scope's entities if it is not
        // visible there.
        ASR::symbol_t* parent = x->m_parent;
        if (parent != nullptr) {
            ASR::symbol_t* new_parent = instantiate_struct_dependency(
                ASRUtils::symbol_get_past_external(parent));
            parent = new_parent != nullptr ? new_parent
                : ASRUtils::import_symbol(al, parent, target_scope,
                    ASR::accessType::Private, "1_");
        }

        ASR::asr_t* result = ASR::make_Struct_t(al, x->base.base.loc,
            new_scope, s2c(al, new_sym_name), nullptr, nullptr, 0, data_member_names.p,
            data_member_names.size(), nullptr, 0, x->m_abi, x->m_access, x->m_is_packed,
            x->m_is_abstract, x->m_is_sequence, nullptr, 0, m_alignment, parent, nullptr, 0, nullptr,
            x->m_is_sealed, x->m_trait_obligations, x->n_trait_obligations, nullptr,
            x->m_qualified_name);
        ASR::symbol_t* struct_sym = ASR::down_cast<ASR::symbol_t>(result);
        ASR::ttype_t* struct_type = ASRUtils::make_StructType_t_util(al, x->base.base.loc, struct_sym, true);
        ASR::Struct_t* struct_ = ASR::down_cast<ASR::Struct_t>(struct_sym);
        struct_->m_struct_signature = struct_type;
        result = (ASR::asr_t*) struct_;

        ASR::symbol_t* s = ASR::down_cast<ASR::symbol_t>(result);
        target_scope->add_symbol(new_sym_name, s);
        if (!is_procedure_local_type(&x->base)) {
            symbol_subs[x->m_name] = s;
        }

        std::vector<std::pair<std::string, ASR::symbol_t*>> instantiation_vector;
        for (auto &sym_pair: x->m_symtab->get_scope()) {
            // instatiate variables first as they might be used in the
            // instantiation of other symbols like StructMethodDeclaration
            if (ASR::is_a<ASR::Variable_t>(*sym_pair.second)) {
                SymbolInstantiator t(al, template_scope, new_scope, type_subs, symbol_subs,
                    ASRUtils::symbol_name(sym_pair.second), sym_pair.second,
                    diagnostics);
                t.instantiate();
            } else {
                instantiation_vector.push_back(sym_pair);
            }
        }

        // instantiate the rest of the symbols
        for (auto &sym_pair: instantiation_vector) {
            SymbolInstantiator t(al, template_scope, new_scope, type_subs, symbol_subs,
                ASRUtils::symbol_name(sym_pair.second), sym_pair.second,
                diagnostics);
            t.instantiate();
        }

        return s;
    }

    ASR::symbol_t* instantiate_ExternalSymbol(ASR::ExternalSymbol_t* x) {
        // A component of a type defined in the template refers to the
        // component of the type's instance. The type is identified by its
        // symbol: `m_module_name` need not name it (see
        // make_struct_member_external_symbol), and a type from elsewhere may
        // share the name of a template entity.
        ASR::symbol_t* x_owner = ASRUtils::get_asr_owner(
            ASRUtils::symbol_get_past_external(x->m_external));
        std::string m_name = x_owner != nullptr ? ASRUtils::symbol_name(x_owner) : "";
        // A component of a type declared in a procedure of the template.
        ASR::symbol_t* local_type = x_owner != nullptr
            && is_procedure_local_type(x_owner) ? x_owner : nullptr;
        if (local_type != nullptr || (x_owner != nullptr
                && ASR::is_a<ASR::Struct_t>(*x_owner)
                && is_in_template(ASRUtils::symbol_parent_symtab(x_owner))
                && symbol_subs.find(m_name) != symbol_subs.end())) {
            ASR::symbol_t* new_local_type = local_type
                ? instantiate_local_type(local_type) : nullptr;
            std::string new_m_name = ASRUtils::symbol_name(new_local_type
                ? new_local_type : symbol_subs[m_name]);
            std::string member_name = x->m_original_name;
            std::string new_e_name = "1_" + new_m_name + "_" + member_name;

            if (target_scope->get_symbol(new_e_name)) {
                return target_scope->get_symbol(new_e_name);
            }

            // The instance itself, not what its local name stands for in the
            // new scope, e.g. a dummy argument of the same name.
            ASR::symbol_t* new_m_sym = new_local_type ? new_local_type
                : ASRUtils::symbol_get_past_external(symbol_subs[m_name]);
            SymbolTable* new_m_symtab = ASRUtils::symbol_symtab(new_m_sym);
            ASR::symbol_t* member_sym = new_m_symtab != nullptr
                ? new_m_symtab->resolve_symbol(member_name) : nullptr;
            if (member_sym != nullptr) {
                ASR::symbol_t* e = ASRUtils::make_struct_member_external_symbol(al,
                    x->base.base.loc, target_scope, new_e_name, member_sym, new_m_name,
                    x->m_access);
                target_scope->add_symbol(new_e_name, e);
                symbol_subs[x->m_name] = e;

                return e;
            }
        }

        ASRUtils::SymbolDuplicator d(al);
        d.duplicate_symbol(x->m_parent_symtab->get_symbol(x->m_name), target_scope);
        ASR::symbol_t *dup = target_scope->get_symbol(x->m_name);
        if (dup && ASR::is_a<ASR::ExternalSymbol_t>(*dup) &&
                x_owner != nullptr && ASR::is_a<ASR::Struct_t>(*x_owner)) {
            ASRUtils::set_struct_member_owner_path(al,
                ASR::down_cast<ASR::ExternalSymbol_t>(dup));
        }
        return dup;
    }

    ASR::symbol_t* instantiate_StructMethodDeclaration(ASR::StructMethodDeclaration_t* x) {
        std::string new_cp_name = target_scope->parent->get_unique_name("__asr_" + std::string(x->m_name), false);
        ASR::symbol_t* cp_proc = x->m_proc;

        SymbolInstantiator t(al, template_scope, target_scope->parent, type_subs, symbol_subs, new_cp_name, cp_proc,
            diagnostics);
        ASR::symbol_t* new_cp_proc = t.instantiate();
        symbol_subs[ASRUtils::symbol_name(cp_proc)] = new_cp_proc;
        ASR::symbol_t* dispatch = nullptr;
        if (x->m_dispatch_proc) {
            std::string dispatch_name = target_scope->parent->get_unique_name(
                new_cp_name + "_dispatch", false);
            SymbolInstantiator dispatch_t(al, template_scope, target_scope->parent,
                type_subs, symbol_subs, dispatch_name, x->m_dispatch_proc,
                diagnostics);
            dispatch = dispatch_t.instantiate();
            symbol_subs[ASRUtils::symbol_name(x->m_dispatch_proc)] = dispatch;
        }

        ASR::symbol_t *new_x = ASR::down_cast<ASR::symbol_t>(ASR::make_StructMethodDeclaration_t(
            al, x->base.base.loc, target_scope, x->m_name, x->m_self_argument,
            s2c(al, new_cp_name), new_cp_proc, x->m_abi, x->m_is_deferred, x->m_is_nopass,
            x->m_access, dispatch));
        target_scope->add_symbol(x->m_name, new_x);

        return new_x;
    }

    // A type-bound operator or assignment of a derived type declared in the
    // template binds the instantiated type's own procedure bindings.
    ASR::symbol_t* instantiate_CustomOperator(ASR::CustomOperator_t* x) {
        ASR::symbol_t* owner = ASRUtils::get_asr_owner(&x->base);
        if (owner == nullptr || !ASR::is_a<ASR::Struct_t>(*owner)) {
            return new_scope->resolve_symbol(x->m_name);
        }
        Vec<ASR::symbol_t*> procs;
        procs.reserve(al, x->n_procs);
        for (size_t i = 0; i < x->n_procs; i++) {
            ASR::symbol_t* proc = x->m_procs[i];
            SymbolInstantiator t(al, template_scope, target_scope, type_subs,
                symbol_subs, ASRUtils::symbol_name(proc), proc, diagnostics);
            procs.push_back(al, t.instantiate());
        }

        ASR::symbol_t* new_x = ASR::down_cast<ASR::symbol_t>(
            ASR::make_CustomOperator_t(al, x->base.base.loc, target_scope,
                s2c(al, new_sym_name), procs.p, procs.size(), x->m_access));
        target_scope->add_symbol(new_sym_name, new_x);

        return new_x;
    }

    static bool is_template_scope(SymbolTable* scope) {
        return scope != nullptr && scope->asr_owner != nullptr
            && ASR::is_a<ASR::symbol_t>(*scope->asr_owner)
            && ASR::is_a<ASR::Template_t>(
                *ASR::down_cast<ASR::symbol_t>(scope->asr_owner));
    }

    // The scope of the innermost template enclosing scope, if any.
    static SymbolTable* enclosing_template_scope(SymbolTable* scope) {
        for (SymbolTable* s = scope; s != nullptr; s = s->parent) {
            if (is_template_scope(s)) {
                return s;
            }
        }
        return nullptr;
    }

    static bool is_in_template(SymbolTable* scope) {
        return enclosing_template_scope(scope) != nullptr;
    }

    // Whether `s` is a type declared in a procedure of the template, rather
    // than in the template itself. Procedures may declare types of the same
    // name, also as one of the template, so such a type is identified by
    // its scope, never by its name.
    static bool is_procedure_local_type(ASR::symbol_t* s) {
        if (!ASR::is_a<ASR::Struct_t>(*s)) {
            return false;
        }
        ASR::symbol_t* owner = ASRUtils::get_asr_owner(s);
        return owner != nullptr && !ASR::is_a<ASR::Template_t>(*owner)
            && is_in_template(ASRUtils::symbol_parent_symtab(s));
    }

    SymbolTable* import_host_scope() {
        SymbolTable* host = target_scope;
        ASR::symbol_t* owner = ASRUtils::get_asr_owner(sym);
        if (owner != nullptr && ASR::is_a<ASR::Struct_t>(*owner)
                && host->parent != nullptr) {
            host = host->parent;
            SymbolTable* source_host = ASRUtils::symbol_parent_symtab(owner);
            while (host->parent != nullptr && is_template_scope(
                    host->asr_owner != nullptr ? host : source_host)) {
                host = host->parent;
                source_host = source_host != nullptr ? source_host->parent : nullptr;
            }
        }
        return host;
    }

    // A structure constructor of a procedure-local type, e.g. in the
    // initializer of a named constant, constructs the instantiated type.
    ASR::asr_t* duplicate_StructConstructor(ASR::StructConstructor_t* x) {
        ASR::asr_t* result = BaseExprStmtDuplicator<SymbolInstantiator>
            ::duplicate_StructConstructor(x);
        ASR::symbol_t* dt_sym = ASRUtils::symbol_get_past_external(x->m_dt_sym);
        result = construct_local_type<ASR::StructConstructor_t>(al, result,
            is_procedure_local_type(dt_sym) ? instantiate_local_type(dt_sym) : nullptr);
        return make_constructor_dt_visible<ASR::StructConstructor_t>(
            al, result, import_host_scope());
    }

    ASR::asr_t* duplicate_StructConstant(ASR::StructConstant_t* x) {
        ASR::asr_t* result = BaseExprStmtDuplicator<SymbolInstantiator>
            ::duplicate_StructConstant(x);
        ASR::symbol_t* dt_sym = ASRUtils::symbol_get_past_external(x->m_dt_sym);
        result = construct_local_type<ASR::StructConstant_t>(al, result,
            is_procedure_local_type(dt_sym) ? instantiate_local_type(dt_sym) : nullptr);
        return make_constructor_dt_visible<ASR::StructConstant_t>(
            al, result, import_host_scope());
    }

    // The instance of the procedure-local type `struct_sym` in the
    // corresponding instantiated procedure, under its own name; it is
    // instantiated when first needed, before or after the entities using it.
    // The instantiated procedure that declares `struct_sym`. A component
    // symbol of a procedure-local type can live in the module, so `sym` is
    // not always nested in that procedure; `source_scope` is the scope that
    // contains the reference and is nested like `target_scope`.
    ASR::symbol_t* instantiate_local_type(ASR::symbol_t* struct_sym) {
        SymbolTable* declared_in = ASRUtils::symbol_parent_symtab(struct_sym);
        SymbolTable* from = ASRUtils::symbol_parent_symtab(sym);
        bool nested = false;
        for (SymbolTable* s = from; s != nullptr; s = s->parent) {
            if (s == declared_in) {
                nested = true;
                break;
            }
        }
        SymbolTable* struct_scope = nullptr;
        if (nested) {
            struct_scope = corresponding_target_scope(declared_in);
        } else if (source_scope != nullptr) {
            SymbolTable* s = source_scope;
            struct_scope = target_scope;
            while (s != nullptr && struct_scope != nullptr && s != declared_in) {
                s = s->parent;
                struct_scope = struct_scope->parent;
            }
            if (s != declared_in) {
                struct_scope = nullptr;
            }
        }
        if (struct_scope == nullptr) {
            ASR::symbol_t* owner = ASRUtils::get_asr_owner(struct_sym);
            while (owner != nullptr && !ASR::is_a<ASR::Function_t>(*owner)
                    && !ASR::is_a<ASR::Program_t>(*owner)) {
                owner = ASRUtils::get_asr_owner(owner);
            }
            if (owner != nullptr && symbol_subs.find(ASRUtils::symbol_name(owner))
                    != symbol_subs.end()) {
                ASR::symbol_t* new_owner = ASRUtils::symbol_get_past_external(
                    symbol_subs[ASRUtils::symbol_name(owner)]);
                struct_scope = ASRUtils::symbol_symtab(new_owner);
            }
        }
        if (struct_scope == nullptr) {
            struct_scope = corresponding_target_scope(declared_in);
        }
        SymbolInstantiator t(al, template_scope, struct_scope, type_subs,
            symbol_subs, ASRUtils::symbol_name(struct_sym), struct_sym,
            diagnostics);
        return t.instantiate();
    }

    // A procedure declared outside the template, e.g. a module procedure,
    // is not instantiated: the existing procedure is referenced from
    // target_scope, through an ExternalSymbol if it is not visible there.
    ASR::symbol_t* reference_host_procedure(ASR::symbol_t* proc) {
        ASR::symbol_t* proc_past = ASRUtils::symbol_get_past_external(proc);
        std::string name = ASRUtils::symbol_name(proc);
        ASR::symbol_t* visible = target_scope->resolve_symbol(name);
        if (visible != nullptr
                && ASRUtils::symbol_get_past_external(visible) == proc_past) {
            return visible;
        }
        SymbolTable* host_scope = ASRUtils::symbol_parent_symtab(proc_past);
        if (host_scope->asr_owner == nullptr
                || !ASR::is_a<ASR::symbol_t>(*host_scope->asr_owner)
                || !ASR::is_a<ASR::Module_t>(
                    *ASR::down_cast<ASR::symbol_t>(host_scope->asr_owner))) {
            return nullptr;
        }
        ASR::Module_t* module = ASR::down_cast<ASR::Module_t>(
            ASR::down_cast<ASR::symbol_t>(host_scope->asr_owner));
        char* original_name = ASRUtils::symbol_name(proc_past);
        std::string ext_name = target_scope->get_unique_name(
            "1_" + std::string(module->m_name) + "_" + original_name, false);
        ASR::symbol_t* e = ASR::down_cast<ASR::symbol_t>(ASR::make_ExternalSymbol_t(
            al, proc_past->base.loc, target_scope, s2c(al, ext_name), proc_past,
            module->m_name, nullptr, 0, original_name, ASR::accessType::Private));
        target_scope->add_symbol(ext_name, e);
        return e;
    }

    // A generic interface declared in a templated procedure: a specific that
    // is part of the template, such as a deferred procedure, is instantiated
    // in the same scope, so that a deferred procedure becomes the procedure
    // it is instantiated with. Any other specific is the existing procedure.
    ASR::symbol_t* instantiate_GenericProcedure(ASR::GenericProcedure_t* x) {
        Vec<ASR::symbol_t*> procs;
        procs.reserve(al, x->n_procs);
        for (size_t i = 0; i < x->n_procs; i++) {
            ASR::symbol_t* proc = x->m_procs[i];
            std::string proc_name = ASRUtils::symbol_name(proc);
            ASR::symbol_t* new_proc = nullptr;
            if (symbol_subs.find(proc_name) == symbol_subs.end()
                    && !is_in_template(ASRUtils::symbol_parent_symtab(proc))) {
                new_proc = reference_host_procedure(proc);
            }
            if (new_proc == nullptr) {
                SymbolInstantiator t(al, template_scope, target_scope, type_subs, symbol_subs,
                    proc_name, proc, diagnostics);
                new_proc = t.instantiate();
            }
            procs.push_back(al, new_proc);
        }

        ASR::symbol_t* new_x = ASR::down_cast<ASR::symbol_t>(
            ASR::make_GenericProcedure_t(al, x->base.base.loc, target_scope,
                s2c(al, new_sym_name), procs.p, procs.size(), x->m_access));
        target_scope->add_symbol(new_sym_name, new_x);

        return new_x;
    }

    // A name in the declaration of a component denotes an entity of the
    // scope enclosing the derived type, never a component, e.g. in
    //     integer, parameter :: k = n*2
    //     integer, parameter :: m = k + 1
    //     type :: w
    //         real :: k
    //         integer :: b(m)
    //     end type
    // the bound is the template's `m`, whose initializer in turn uses the
    // template's `k`. The instantiated type's scope holds only its own
    // members, and the scope of the instantiation may declare its own `m`
    // or `k`, before or after the instantiation. So a variable of the
    // template used in the declaration of a component, or of a variable of
    // the template instantiated in its own scope, is its substitution, or
    // else is instantiated once in the corresponding enclosing scope, like
    // the other dependencies of the instantiation, and is shared by all the
    // declarations that use it.
    ASR::symbol_t* instantiate_template_dependency(ASR::symbol_t* v) {
        ASR::symbol_t* owner = ASRUtils::get_asr_owner(sym);
        ASR::symbol_t* new_owner = target_scope->asr_owner
            && ASR::is_a<ASR::symbol_t>(*target_scope->asr_owner)
            ? ASR::down_cast<ASR::symbol_t>(target_scope->asr_owner) : nullptr;
        ASR::symbol_t* v_owner = ASRUtils::get_asr_owner(v);
        bool in_component = owner != nullptr && ASR::is_a<ASR::Struct_t>(*owner)
            && new_owner != nullptr && ASR::is_a<ASR::Struct_t>(*new_owner);
        bool in_template_variable = instantiates_own_scope
            && is_template_variable(sym);
        if (!ASR::is_a<ASR::Variable_t>(*v)
                || v_owner == nullptr || !ASR::is_a<ASR::Template_t>(*v_owner)) {
            return nullptr;
        }
        std::string name = ASRUtils::symbol_name(v);
        bool in_nested_template = is_nested_template_entity(template_scope, v);
        if (!(in_component || in_template_variable || in_nested_template)) {
            return nullptr;
        }
        SymbolTable* scope = corresponding_target_scope(
            ASRUtils::symbol_parent_symtab(v));
        if (in_nested_template) {
            // The copy of a nested template has all of its entities,
            // including its deferred constants, under their own names, and
            // every declaration in the copy refers to them.
            SymbolInstantiator t(al, template_scope, scope, type_subs, symbol_subs, name, v,
                diagnostics);
            t.instantiates_own_scope = true;
            return t.instantiate();
        }
        if (symbol_subs.find(name) != symbol_subs.end()) {
            return symbol_subs[name];
        }
        if (ASRUtils::is_template_arg(v_owner, name)) {
            return nullptr;
        }
        std::string new_name = scope->get_unique_name("__asr_" + name, false);
        SymbolInstantiator t(al, template_scope, scope, type_subs, symbol_subs, new_name, v,
            diagnostics);
        t.instantiates_own_scope = true;
        symbol_subs[name] = t.instantiate();
        return symbol_subs[name];
    }

    ASR::asr_t* duplicate_Var(ASR::Var_t *x) {
        ASR::symbol_t* dependency = instantiate_template_dependency(x->m_v);
        if (dependency != nullptr) {
            return ASR::make_Var_t(al, x->base.base.loc, dependency);
        }

        std::string sym_name = ASRUtils::symbol_name(x->m_v);

        ASR::symbol_t* owner = ASRUtils::get_asr_owner(this->sym);
        ASR::symbol_t* v_owner = ASRUtils::get_asr_owner(x->m_v);
        if (owner != nullptr && ASR::is_a<ASR::Struct_t>(*owner)
                && v_owner != nullptr && ASR::is_a<ASR::Function_t>(*v_owner)
                && ASR::is_a<ASR::Variable_t>(*x->m_v)
                && is_in_template(ASRUtils::symbol_parent_symtab(x->m_v))) {
            // A name in the declaration of a component of a type declared
            // in a procedure of the template, e.g. `kk` in `integer ::
            // b(kk)`, denotes an entity of that procedure, never one of the
            // instantiated type's own scope.
            SymbolInstantiator t(al, template_scope, corresponding_target_scope(
                ASRUtils::symbol_parent_symtab(x->m_v)), type_subs, symbol_subs,
                sym_name, x->m_v, diagnostics);
            return ASR::make_Var_t(al, x->base.base.loc, t.instantiate());
        }

        SymbolInstantiator t(al, template_scope, new_scope, type_subs, symbol_subs, sym_name, x->m_v,
            diagnostics);
        if (ASR::is_a<ASR::Function_t>(*this->sym) && new_scope != target_scope) {
            t.source_scope = ASR::down_cast<ASR::Function_t>(this->sym)->m_symtab;
        } else if (ASR::is_a<ASR::Variable_t>(*this->sym)) {
            t.source_scope = ASRUtils::symbol_parent_symtab(this->sym);
        }
        ASR::symbol_t* sym = t.instantiate();

        return ASR::make_Var_t(al, x->base.base.loc, sym);
    }

    // A declaration can call a procedure of the template, such as the getter
    // the semantics generate for a host-module variable used as an
    // explicit-shape bound. The call must refer to the instantiated
    // procedure, which is created in the corresponding scope of this
    // instantiation, like a type the ONLY list does not name; its body is
    // completed by BodyInstantiator::instantiate_Variable.
    ASR::asr_t* duplicate_FunctionCall(ASR::FunctionCall_t* x) {
        ASR::asr_t* call = BaseExprStmtDuplicator<SymbolInstantiator>::duplicate_FunctionCall(x);
        if (!is_template_procedure(x->m_name)) {
            return call;
        }
        std::string call_name = ASRUtils::symbol_name(x->m_name);
        if (symbol_subs.find(call_name) == symbol_subs.end()) {
            SymbolTable* scope = corresponding_target_scope(
                ASRUtils::symbol_parent_symtab(x->m_name));
            std::string name = scope->get_unique_name("__asr_" + call_name, false);
            SymbolInstantiator t(al, template_scope, scope, type_subs, symbol_subs, name, x->m_name,
                diagnostics);
            t.instantiate();
        }
        ASR::FunctionCall_t* new_call = ASR::down_cast2<ASR::FunctionCall_t>(call);
        new_call->m_name = symbol_subs[call_name];
        if (x->m_original_name == x->m_name) {
            new_call->m_original_name = new_call->m_name;
        }
        return call;
    }

    ASR::asr_t* duplicate_PointerNullConstant(ASR::PointerNullConstant_t* x) {
        auto *copy = ASR::down_cast2<ASR::PointerNullConstant_t>(
            BaseExprStmtDuplicator::duplicate_PointerNullConstant(x));
        auto *original_type = ASRUtils::extract_type(x->m_type);
        if (!copy->m_var_expr && ASR::is_a<ASR::TypeParameter_t>(*original_type) &&
                ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(copy->m_type))) {
            // A deferred type has no nominal mold yet. A concrete derived
            // type needs its declaration as well as its specialized layout.
            auto *parameter = ASR::down_cast<ASR::TypeParameter_t>(original_type);
            auto argument = type_subs.find(parameter->m_param);
            if (argument != type_subs.end() && argument->second.second) {
                copy->m_var_expr = ASRUtils::EXPR(ASR::make_Var_t(al,
                    x->base.base.loc, ASRUtils::import_type_declaration(al,
                        argument->second.second, new_scope)));
            }
        }
        return &copy->base.base;
    }

    /* require */

    ASR::require_instantiation_t* duplicate_Require(ASR::Require_t* x) {
        SetChar r_args;
        r_args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            char* r_arg_i = x->m_args[i];
            r_args.push_back(al, r_arg_i);
        }

        return ASR::down_cast<ASR::require_instantiation_t>(
            ASR::make_Require_t(al, x->base.base.loc, s2c(al, x->m_name), r_args.p, r_args.size()));
    }

    /* utility */

    // Initializer expression types are duplicated recursively, including
    // pointer/array wrappers; substitute their leaves without changing the
    // shared generic definition.
    ASR::asr_t* duplicate_TypeParameter(ASR::TypeParameter_t* x) {
        return &substitute_type(nullptr, &x->base)->base;
    }

    // The scope of this instantiation that corresponds to `source_ancestor`,
    // a scope of the template enclosing the symbol being instantiated.
    SymbolTable* corresponding_target_scope(SymbolTable* source_ancestor) {
        SymbolTable* source_scope = ASRUtils::symbol_parent_symtab(sym);
        SymbolTable* scope = target_scope;
        while (source_scope != source_ancestor) {
            LCOMPILERS_ASSERT(source_scope != nullptr && scope != nullptr);
            source_scope = source_scope->parent;
            scope = scope->parent;
        }
        LCOMPILERS_ASSERT(scope != nullptr);
        return scope;
    }

    // The instance of the derived type `struct_sym`, or nullptr if this
    // instantiation has none. A type declared in a procedure of the template
    // is instantiated in the corresponding instantiated procedure. An ONLY
    // list need not name the types that the listed entities use, such as a
    // type's parent type, so a type of the template without an instance yet
    // is instantiated in the corresponding template scope, shared by all
    // entities of this instantiation.
    ASR::symbol_t* instantiate_struct_dependency(ASR::symbol_t* struct_sym) {
        if (is_procedure_local_type(struct_sym)) {
            return instantiate_local_type(struct_sym);
        }
        std::string struct_name = ASRUtils::symbol_name(struct_sym);
        ASR::symbol_t* owner = ASRUtils::get_asr_owner(struct_sym);
        if (symbol_subs.find(struct_name) == symbol_subs.end()
                && owner != nullptr && ASR::is_a<ASR::Template_t>(*owner)) {
            SymbolTable* struct_scope = corresponding_target_scope(
                ASRUtils::symbol_parent_symtab(struct_sym));
            std::string name = struct_scope->get_unique_name("__asr_" + struct_name, false);
            SymbolInstantiator t(al, template_scope, struct_scope, type_subs, symbol_subs, name,
                struct_sym, diagnostics);
            t.instantiate();
        }
        if (symbol_subs.find(struct_name) != symbol_subs.end()) {
            return symbol_subs[struct_name];
        }
        return nullptr;
    }

    ASR::ttype_t* substitute_type(ASR::expr_t* expr, ASR::ttype_t *ttype) {
        switch (ttype->type) {
            case (ASR::ttypeType::TypeParameter) : {
                ASR::TypeParameter_t *param = ASR::down_cast<ASR::TypeParameter_t>(ttype);
                if (type_subs.find(param->m_param) == type_subs.end()) {
                    // A parameter of a nested template, left deferred
                    return ASRUtils::duplicate_type(al, ttype);
                }
                ASR::ttype_t *result = ASRUtils::substitute_class_type_parameter(al, param,
                    ASRUtils::duplicate_type(al, type_subs[param->m_param].first),
                    type_subs[param->m_param].second);
                if (ASR::is_a<ASR::TraitObjectType_t>(*result)) {
                    result = substitute_trait_parameter_object(al, result, type_subs, target_scope);
                }
                return ASRUtils::import_trait_type(al, result, target_scope);
            } 
            case (ASR::ttypeType::List) : {
                ASR::List_t *tlist = ASR::down_cast<ASR::List_t>(ttype);
                return ASRUtils::TYPE(ASR::make_List_t(al, ttype->base.loc,
                    substitute_type(expr, tlist->m_type)));
            }
            case (ASR::ttypeType::StructType) : {
                ASR::StructType_t *s = ASR::down_cast<ASR::StructType_t>(ttype);
                ASR::symbol_t* struct_sym = ASRUtils::symbol_get_past_external(
                    ASRUtils::get_struct_sym_from_struct_expr(expr));
                ASR::symbol_t* new_struct_sym = instantiate_struct_dependency(struct_sym);
                if (new_struct_sym != nullptr) {
                    ttype = ASRUtils::make_StructType_t_util(
                        al, ttype->base.loc, new_struct_sym, s->m_is_cstruct);
                }
                return ASRUtils::import_trait_type(al, ttype, target_scope);
            }
            case (ASR::ttypeType::String) : {
                // The length, e.g. `character(len=n)`, may refer to a
                // deferred constant, or to another entity of the template
                // such as a dummy argument or a named constant of the same
                // procedure. A constant length is folded, as the frontend
                // does for the same declaration outside a template.
                ASR::String_t *s = ASR::down_cast<ASR::String_t>(ttype);
                ASR::expr_t *len = duplicate_expr(s->m_len);
                if (len && ASRUtils::expr_value(len)) {
                    len = ASRUtils::expr_value(len);
                }
                return ASRUtils::TYPE(ASR::make_String_t(al, ttype->base.loc,
                    s->m_kind, len, s->m_len_kind, s->m_physical_type));
            }
            case (ASR::ttypeType::Array) : {
                ASR::Array_t *a = ASR::down_cast<ASR::Array_t>(ttype);
                ASR::ttype_t *t = substitute_type(expr, a->m_type);
                ASR::array_physical_typeType phys = a->m_physical_type;
                ASR::dimension_t* m_dims = nullptr;
                size_t n_dims = ASRUtils::extract_dimensions_from_ttype(ttype, m_dims);
                Vec<ASR::dimension_t> new_dims;
                new_dims.reserve(al, n_dims);
                for (size_t i = 0; i < n_dims; i++) {
                    ASR::dimension_t old_dim = m_dims[i];
                    ASR::dimension_t new_dim;
                    new_dim.loc = old_dim.loc;
                    new_dim.m_start = duplicate_expr(old_dim.m_start);
                    new_dim.m_length = duplicate_expr(old_dim.m_length);
                    new_dims.push_back(al, new_dim);
                }
                if (phys == ASR::array_physical_typeType::DescriptorArray) {
                    return ASRUtils::make_Array_t_util(al, t->base.loc,
                        t, new_dims.p, new_dims.size());
                }
                return ASRUtils::make_Array_t_util(al, t->base.loc,
                    t, new_dims.p, new_dims.size(), ASR::abiType::Source,
                    false, phys, true);
            }
            case (ASR::ttypeType::Allocatable) : {
                ASR::Allocatable_t *a = ASR::down_cast<ASR::Allocatable_t>(ttype);
                return ASRUtils::TYPE(ASRUtils::make_Allocatable_t_util(al, ttype->base.loc,
                    substitute_type(expr, a->m_type)));
            }
            case (ASR::ttypeType::Pointer) : {
                ASR::Pointer_t *p = ASR::down_cast<ASR::Pointer_t>(ttype);
                return ASRUtils::make_Pointer_t_util(al, ttype->base.loc,
                    substitute_type(expr, p->m_type));
            }
            case (ASR::ttypeType::TraitObjectType) :
            case (ASR::ttypeType::TraitOwnerList) : {
                return ASRUtils::import_trait_type(al,
                    substitute_trait_parameter_object(al, ttype, type_subs, target_scope),
                    target_scope);
            }
            default : return ttype;
        }
    }

    ASR::asr_t *duplicate_TraitObjectType(ASR::TraitObjectType_t *x) {
        return &ASRUtils::import_trait_type(al,
            substitute_trait_parameter_object(al, &x->base, type_subs, target_scope),
            target_scope)->base;
    }

};

class BodyInstantiator : public ASR::BaseExprStmtDuplicator<BodyInstantiator>
{
public:
    SymbolTable* new_scope;
    SymbolTable* old_scope = nullptr;   // scope of the template that new_scope instantiates
    std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs;
    std::map<std::string,ASR::symbol_t*>& symbol_subs;
    std::set<ASR::symbol_t*>& instantiated_bodies;
    ASR::symbol_t* new_sym;
    ASR::symbol_t* sym;
    SetChar dependencies;
    // The scope of the template being instantiated, see SymbolInstantiator.
    SymbolTable* template_scope;

    BodyInstantiator(Allocator &al,
            SymbolTable* template_scope,
            std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs,
            std::map<std::string,ASR::symbol_t*>& symbol_subs,
            ASR::symbol_t* new_sym, ASR::symbol_t* sym,
            std::set<ASR::symbol_t*>& instantiated_bodies):
        BaseExprStmtDuplicator(al),
        type_subs{type_subs},
        symbol_subs{symbol_subs},
        instantiated_bodies{instantiated_bodies},
        new_sym{new_sym}, sym{sym}, template_scope{template_scope}
        {}

    void instantiate() {
        // A bound procedure's passed-object argument leads back to its type.
        // Mark symbols before descending, sharing the state across selections.
        if (!instantiated_bodies.insert(new_sym).second) {
            return;
        }
        switch (sym->type) {
            case (ASR::symbolType::Function) : {
                LCOMPILERS_ASSERT(ASR::is_a<ASR::Function_t>(*new_sym));
                ASR::Function_t* x = ASR::down_cast<ASR::Function_t>(sym);
                instantiate_Function(x);
                break;
            }
            case (ASR::symbolType::Template) : {
                LCOMPILERS_ASSERT(ASR::is_a<ASR::Template_t>(*new_sym));
                ASR::Template_t* x = ASR::down_cast<ASR::Template_t>(sym);
                instantiate_Template(x);
                break;
            }
            case (ASR::symbolType::Variable) : {
                instantiate_Variable(ASR::down_cast<ASR::Variable_t>(sym));
                break;
            }
            case (ASR::symbolType::Struct) : {
                LCOMPILERS_ASSERT(ASR::is_a<ASR::Struct_t>(*new_sym));
                ASR::Struct_t* x = ASR::down_cast<ASR::Struct_t>(sym);
                instantiate_Struct(x);
                break;
            }
            case (ASR::symbolType::StructMethodDeclaration) : {
                LCOMPILERS_ASSERT(ASR::is_a<ASR::StructMethodDeclaration_t>(*new_sym));
                ASR::StructMethodDeclaration_t* x = ASR::down_cast<ASR::StructMethodDeclaration_t>(sym);
                instantiate_StructMethodDeclaration(x);
                break;
            }
            case (ASR::symbolType::ExternalSymbol) : {
                break;
            }
            case (ASR::symbolType::ScopedVariableAttribute) : {
                // Its variable reference was remapped with the declaration;
                // there is no executable body to instantiate.
                LCOMPILERS_ASSERT(ASR::is_a<ASR::ScopedVariableAttribute_t>(*new_sym));
                break;
            }
            case (ASR::symbolType::CustomOperator) : {
                break;
            }
            case (ASR::symbolType::GenericProcedure) : {
                break;
            }
            case (ASR::symbolType::TraitConstraint) :
            case (ASR::symbolType::TraitAssociatedType) :
            case (ASR::symbolType::Trait) : {
                break;
            }
            default: {
                std::string sym_name = ASRUtils::symbol_name(sym);
                throw LCompilersException("Instantiation body of " + sym_name
                    + " symbol is not supported");
            };
        }
    }

    // Instantiates the symbols of `old_scope` into `new_scope`, with their
    // bodies, and returns the instantiated statements of `stmts`.
    Vec<ASR::stmt_t*> instantiate_local_scope(ASR::stmt_t** stmts, size_t n_stmts) {
        for (auto const &sym_pair: old_scope->get_scope()) {
            ASR::symbol_t* sym_i = sym_pair.second;
            if (is_erased_binder_alias(sym_i, type_subs)) continue;

            SymbolInstantiator t_i(al, template_scope, new_scope, type_subs, symbol_subs, sym_pair.first, sym_i);
            ASR::symbol_t* new_sym_i = t_i.instantiate();

            if (ASR::is_a<ASR::AssociateBlock_t>(*sym_i)) {
                // Part of this procedure's body, so it shares its
                // dependencies.
                instantiate_scoped_body(ASR::down_cast<ASR::AssociateBlock_t>(sym_i),
                    ASR::down_cast<ASR::AssociateBlock_t>(new_sym_i));
                continue;
            }
            if (ASR::is_a<ASR::Block_t>(*sym_i)) {
                instantiate_scoped_body(ASR::down_cast<ASR::Block_t>(sym_i),
                    ASR::down_cast<ASR::Block_t>(new_sym_i));
                continue;
            }

            BodyInstantiator t_b(al, template_scope, type_subs, symbol_subs, new_sym_i, sym_i,
                instantiated_bodies);
            t_b.instantiate();
        }

        // A component import created while a procedure enclosing the
        // instantiation was still being declared names its type by the local
        // name; name it by its path now that the procedure exists.
        for (auto const &sym_pair: new_scope->get_scope()) {
            if (!ASR::is_a<ASR::ExternalSymbol_t>(*sym_pair.second)) {
                continue;
            }
            ASR::ExternalSymbol_t* e = ASR::down_cast<ASR::ExternalSymbol_t>(sym_pair.second);
            ASR::symbol_t* e_owner = ASRUtils::get_asr_owner(
                ASRUtils::symbol_get_past_external(e->m_external));
            if (e->n_scope_names == 0 && e_owner != nullptr
                    && ASR::is_a<ASR::Struct_t>(*e_owner)) {
                ASRUtils::set_struct_member_owner_path(al, e);
            }
        }

        // Procedures called in the declarations, such as the getter of a
        // host-module variable used as a bound, are dependencies too.
        DeclarationCallCollector calls;
        for (auto const &sym_pair: new_scope->get_scope()) {
            if (ASR::is_a<ASR::Variable_t>(*sym_pair.second)) {
                calls.collect(*ASR::down_cast<ASR::Variable_t>(sym_pair.second));
            }
        }
        for (ASR::symbol_t* proc: calls.procedures) {
            ADD_ASR_DEPENDENCIES(new_scope, proc, dependencies);
        }

        Vec<ASR::stmt_t*> body;
        body.reserve(al, n_stmts);
        for (size_t i=0; i<n_stmts; i++) {
            ASR::stmt_t *new_body = this->duplicate_stmt(stmts[i]);
            if (new_body != nullptr) {
                body.push_back(al, new_body);
            }
        }
        return body;
    }

    template <typename Block>
    void instantiate_scoped_body(Block* x, Block* new_b) {
        SymbolTable* outer_old_scope = old_scope;
        SymbolTable* outer_new_scope = new_scope;
        old_scope = x->m_symtab;
        new_scope = new_b->m_symtab;
        Vec<ASR::stmt_t*> body = instantiate_local_scope(x->m_body, x->n_body);
        new_b->m_body = body.p;
        new_b->n_body = body.size();
        old_scope = outer_old_scope;
        new_scope = outer_new_scope;
    }

    void instantiate_Function(ASR::Function_t* x) {
        ASR::Function_t* new_f = ASR::down_cast<ASR::Function_t>(new_sym);
        new_scope = new_f->m_symtab;
        old_scope = x->m_symtab;
        Vec<ASR::stmt_t*> body;
        body.reserve(al, x->n_body + 2);
        // For a method of an erased generic derived type, load each local
        // descriptor variable from the corresponding hidden component of `self`.
        if (new_f->n_args > 0 && ASR::is_a<ASR::Var_t>(*new_f->m_args[0])) {
            ASR::symbol_t *self_sym = ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::Var_t>(new_f->m_args[0])->m_v);
            ASR::Variable_t *self_var = ASRUtils::get_variable_from_symbol(self_sym);
            ASR::symbol_t *self_decl = self_var && self_var->m_type_declaration
                ? ASRUtils::symbol_get_past_external(self_var->m_type_declaration) : nullptr;
            if (self_decl && ASR::is_a<ASR::Struct_t>(*self_decl)) {
                auto *self_struct = ASR::down_cast<ASR::Struct_t>(self_decl);
                for (size_t i = 0; i < self_struct->n_members; i++) {
                    ASR::symbol_t *member = self_struct->m_symtab->get_symbol(
                        self_struct->m_members[i]);
                    if (!member || !ASRUtils::trait_descriptor_variable(member)) continue;
                    ASR::symbol_t *local_desc = new_scope->get_symbol(self_struct->m_members[i]);
                    if (!local_desc || !ASRUtils::trait_descriptor_variable(local_desc)) continue;
                    auto *local_var = ASR::down_cast<ASR::Variable_t>(local_desc);
                    if (local_var->m_intent != ASR::intentType::Local) continue;
                    ASR::symbol_t *member_ref = ASRUtils::import_struct_instance_member(
                        al, member, new_scope);
                    ASR::expr_t *lhs = ASRUtils::EXPR(ASR::make_Var_t(
                        al, x->base.base.loc, local_desc));
                    ASR::expr_t *rhs = ASRUtils::EXPR(ASR::make_StructInstanceMember_t(
                        al, x->base.base.loc, new_f->m_args[0], member_ref,
                        ASRUtils::duplicate_type(al, local_var->m_type), nullptr));
                    body.push_back(al, ASRUtils::STMT(ASRUtils::make_Assignment_t_util(
                        al, x->base.base.loc, lhs, rhs, nullptr, false, false)));
                }
            }
        }
        Vec<ASR::stmt_t*> duplicated_body = instantiate_local_scope(x->m_body, x->n_body);
        for (size_t i = 0; i < duplicated_body.size(); i++) {
            body.push_back(al, duplicated_body[i]);
        }

        SetChar deps_vec;
        deps_vec.reserve(al, new_f->n_dependencies + dependencies.size());
        for (size_t i=0; i<new_f->n_dependencies; i++) {
            char* dep = new_f->m_dependencies[i];
            deps_vec.push_back(al, dep);
        }
        for (size_t i=0; i<dependencies.size(); i++) {
            char* dep = dependencies[i];
            deps_vec.push_back(al, dep);
        }

        new_f->m_body = body.p;
        new_f->n_body = body.size();
        new_f->m_dependencies = deps_vec.p;
        new_f->n_dependencies = deps_vec.size();
        retain_trait_lifecycle_effects(*new_f);
    }

    void instantiate_Variable(ASR::Variable_t* x) {
        // Symbol instantiation creates the template procedures called in the
        // declaration without their bodies; complete them here.
        DeclarationCallCollector calls;
        calls.collect(*x);
        for (ASR::symbol_t* proc: calls.procedures) {
            if (!is_template_procedure(proc)) {
                continue;
            }
            auto it = symbol_subs.find(ASRUtils::symbol_name(proc));
            if (it != symbol_subs.end()) {
                BodyInstantiator t(al, template_scope, type_subs, symbol_subs, it->second, proc,
                    instantiated_bodies);
                t.instantiate();
            }
        }

        ASR::symbol_t* type_decl = ASRUtils::symbol_get_past_external(x->m_type_declaration);
        if (type_decl == nullptr || !ASR::is_a<ASR::Struct_t>(*type_decl)) {
            return;
        }
        ASR::symbol_t* owner = ASRUtils::get_asr_owner(type_decl);
        if (owner == nullptr || !ASR::is_a<ASR::Template_t>(*owner)) {
            return;
        }
        ASR::Variable_t* new_v = ASR::down_cast<ASR::Variable_t>(
            ASRUtils::symbol_get_past_external(new_sym));
        ASR::symbol_t* new_type_decl = ASRUtils::symbol_get_past_external(new_v->m_type_declaration);
        LCOMPILERS_ASSERT(new_type_decl != nullptr && ASR::is_a<ASR::Struct_t>(*new_type_decl));
        if (new_type_decl != type_decl) {
            // Symbol instantiation creates implicit types and method signatures;
            // complete their bodies here, once the template's bodies exist.
            BodyInstantiator t(al, template_scope, type_subs, symbol_subs, new_type_decl, type_decl,
                instantiated_bodies);
            t.instantiate();
        }
    }

    void instantiate_Template(ASR::Template_t* x) {
        ASR::Template_t* new_t = ASR::down_cast<ASR::Template_t>(new_sym);
        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> nested_type_subs =
            nested_template_type_subs(x, type_subs);

        for (auto const &sym_pair: new_t->m_symtab->get_scope()) {
            ASR::symbol_t* new_sym_i = sym_pair.second;
            ASR::symbol_t* sym_i = x->m_symtab->get_symbol(
                sym_pair.first == new_t->m_name &&
                    ASR::is_a<ASR::Function_t>(*new_sym_i) ? x->m_name : sym_pair.first);
            // A symbol added to the copy itself, such as the static adapter
            // a generic type's instance binds a requirement of its method
            // to, has its own body already.
            if (sym_i == nullptr) continue;

            BodyInstantiator t(al, template_scope, nested_type_subs, symbol_subs, new_sym_i, sym_i,
                instantiated_bodies);
            t.instantiate();
        }
    }

    void instantiate_Struct(ASR::Struct_t* x) {
        ASR::Struct_t* new_s = ASR::down_cast<ASR::Struct_t>(new_sym);

        // The instance of a parent type of the template gets the bodies of its
        // bound procedures as well. Any other parent is merely referenced.
        if (x->m_parent != nullptr) {
            ASR::symbol_t* new_parent = ASRUtils::symbol_get_past_external(new_s->m_parent);
            ASR::symbol_t* parent = ASRUtils::symbol_get_past_external(x->m_parent);
            // A generic type instance's parent instance is completed with
            // its own type arguments.
            if (new_parent != parent && entity_template_scope(parent) == template_scope) {
                BodyInstantiator t(al, template_scope, type_subs, symbol_subs, new_parent,
                    parent, instantiated_bodies);
                t.instantiate();
            }
        }

        for (auto const &sym_pair: new_s->m_symtab->get_scope()) {
            ASR::symbol_t* new_sym_i = sym_pair.second;
            ASR::symbol_t* sym_i = x->m_symtab->get_symbol(sym_pair.first);
            // A symbol the copy has and the source does not, such as an
            // import a generic type's instance records, has no body.
            if (sym_i == nullptr) continue;

            BodyInstantiator t(al, template_scope, type_subs, symbol_subs, new_sym_i, sym_i,
                instantiated_bodies);
            t.instantiate();
        }
    }

    void instantiate_StructMethodDeclaration(ASR::StructMethodDeclaration_t* x) {
        ASR::symbol_t *owner = ASRUtils::get_asr_owner(&x->base);
        if (owner && ASR::is_a<ASR::Struct_t>(*owner) &&
                ASRUtils::is_symbolic_generic_instance(*ASR::down_cast<ASR::Struct_t>(owner))) {
            return;
        }
        ASR::StructMethodDeclaration_t* new_c = ASR::down_cast<ASR::StructMethodDeclaration_t>(new_sym);

        ASR::symbol_t* new_proc = new_c->m_proc;
        ASR::symbol_t* proc = x->m_proc;

        BodyInstantiator t(al, template_scope, type_subs, symbol_subs, new_proc, proc,
            instantiated_bodies);
        t.instantiate();
        if (x->m_dispatch_proc) {
            BodyInstantiator dispatch_t(al, template_scope, type_subs, symbol_subs,
                new_c->m_dispatch_proc, x->m_dispatch_proc, instantiated_bodies);
            dispatch_t.instantiate();
        }
    }

    /* expr */

    ASR::asr_t* duplicate_Var(ASR::Var_t* x) {
        std::string sym_name = ASRUtils::symbol_name(x->m_v);

        // A variable of the procedure used in its associate block.
        SymbolTable* scope = instantiated_enclosing_scope(old_scope, new_scope,
            ASRUtils::symbol_parent_symtab(x->m_v));
        if (is_nested_template_entity(template_scope, x->m_v)) {
            // An entity of the copy of a nested template, which encloses
            // the procedure.
            SymbolTable* source_scope = old_scope;
            scope = new_scope;
            while (source_scope != ASRUtils::symbol_parent_symtab(x->m_v)) {
                LCOMPILERS_ASSERT(source_scope != nullptr && scope != nullptr);
                source_scope = source_scope->parent;
                scope = scope->parent;
            }
        }
        SymbolInstantiator t_i(al, template_scope, scope, type_subs, symbol_subs, sym_name, x->m_v);
        // The template scope that `scope` instantiates: the scopes are
        // nested alike, so it is as many levels up from old_scope.
        SymbolTable* source_scope = old_scope;
        for (SymbolTable* s = new_scope; s != scope && source_scope != nullptr;
                s = s->parent) {
            source_scope = source_scope->parent;
        }
        t_i.source_scope = source_scope;
        ASR::symbol_t* sym = t_i.instantiate();

        BodyInstantiator t_b(al, template_scope, type_subs, symbol_subs, sym, x->m_v,
            instantiated_bodies);
        t_b.instantiate();

        return ASR::make_Var_t(al, x->base.base.loc, sym);
    }

    static bool generic_has_specific(ASR::symbol_t* generic,
            ASR::symbol_t* specific) {
        generic = ASRUtils::symbol_get_past_external(generic);
        ASR::symbol_t** procs;
        size_t n_procs;
        if (ASR::is_a<ASR::GenericProcedure_t>(*generic)) {
            ASR::GenericProcedure_t* gp = ASR::down_cast<ASR::GenericProcedure_t>(generic);
            procs = gp->m_procs;
            n_procs = gp->n_procs;
        } else if (ASR::is_a<ASR::CustomOperator_t>(*generic)) {
            ASR::CustomOperator_t* op = ASR::down_cast<ASR::CustomOperator_t>(generic);
            procs = op->m_procs;
            n_procs = op->n_procs;
        } else {
            return false;
        }
        specific = ASRUtils::symbol_get_past_external(specific);
        for (size_t i = 0; i < n_procs; i++) {
            if (ASRUtils::symbol_get_past_external(procs[i]) == specific) {
                return true;
            }
        }
        return false;
    }

    // A call through a generic interface or a defined operator keeps naming
    // it, unless it is not visible from the instantiation, as a generic of the
    // template or one that the template's host module imports. The call then
    // names the generic of the same name visible from it that has the call's
    // resolved specific `name`: the instantiation of the template's generic,
    // or the host's generic imported along with the template. Without one,
    // e.g. because an only-list omits or renames it, the call only refers to
    // `name`.
    ASR::symbol_t* instantiate_original_name(ASR::symbol_t* original_name,
            ASR::symbol_t* name) {
        if (original_name == nullptr
                || ASRUtils::is_visible_from(original_name, new_scope)) {
            return original_name;
        }
        ASR::symbol_t* generic = ASRUtils::symbol_get_past_external(original_name);
        if (!ASR::is_a<ASR::GenericProcedure_t>(*generic)
                && !ASR::is_a<ASR::CustomOperator_t>(*generic)) {
            return original_name;
        }
        ASR::symbol_t* new_original_name = new_scope->resolve_symbol(
            ASRUtils::symbol_name(original_name));
        if (new_original_name != nullptr
                && generic_has_specific(new_original_name, name)) {
            return new_original_name;
        }
        return nullptr;
    }

    ASR::asr_t *duplicate_TraitObjectType(ASR::TraitObjectType_t *x) {
        if (ASRUtils::trait_descriptor_variable(x->m_contract)) {
            if (ASR::symbol_t *local = new_scope->resolve_symbol(
                    ASRUtils::symbol_name(x->m_contract))) {
                if (ASRUtils::trait_descriptor_variable(local)) {
                    return ASR::make_TraitObjectType_t(al, x->base.base.loc, local);
                }
            }
        }
        return &ASRUtils::import_trait_type(al, substitute_trait_parameter_object(
            al, &x->base, type_subs, new_scope), new_scope)->base;
    }

    // `class is (P)` of a trait parameter P queries the trait bound to P,
    // with the retroactive conformances to it visible where the generic is
    // defined or instantiated (recorded under trait_guard_witness_key), or
    // stays a query of the binder P is forwarded to.
    template <typename T>
    void substitute_trait_parameter_query(T *query, ASR::symbol_t *contract) {
        if (!ASRUtils::trait_parameter_binder(contract)) return;
        query->m_contract = substitute_trait_parameter_contract(al, contract, type_subs,
            new_scope);
        // An erased entry queries the trait of its descriptor dummy, by the
        // conformances declared with the dynamic type only (E10).
        if (ASRUtils::trait_parameter_binder(query->m_contract) ||
                ASRUtils::trait_descriptor_variable(query->m_contract)) return;
        Vec<ASR::symbol_t*> witnesses;
        witnesses.reserve(al, 0);
        for (size_t i = 0; ; i++) {
            auto witness = symbol_subs.find(ASRUtils::trait_guard_witness_key(
                ASRUtils::symbol_name(contract), i));
            if (witness == symbol_subs.end()) break;
            witnesses.push_back(al, witness->second);
        }
        query->m_witnesses = witnesses.p;
        query->n_witnesses = witnesses.size();
    }

    ASR::asr_t *duplicate_TraitConforms(ASR::TraitConforms_t *x) {
        auto *query = ASR::down_cast2<ASR::TraitConforms_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_TraitConforms(x));
        substitute_trait_parameter_query(query, x->m_contract);
        return &query->base.base;
    }

    ASR::asr_t *duplicate_TraitDiscover(ASR::TraitDiscover_t *x) {
        auto *query = ASR::down_cast2<ASR::TraitDiscover_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_TraitDiscover(x));
        substitute_trait_parameter_query(query, x->m_contract);
        return &query->base.base;
    }

    // The descriptor dummy of the procedure whose body is being instantiated
    // for the erased trait parameter `parameter` (E10).
    ASR::expr_t *erased_descriptor(const std::string &parameter, const Location &loc) {
        ASR::Function_t *owner = ASRUtils::trait_erased_owner(new_scope);
        ASR::Variable_t *dummy = owner ? ASRUtils::trait_descriptor_dummy(*owner, parameter)
            : nullptr;
        if (!dummy) {
            if (ASR::symbol_t *local = new_scope->resolve_symbol(
                    trait_descriptor_dummy_name(parameter))) {
                dummy = ASRUtils::trait_descriptor_variable(local);
            }
        }
        LCOMPILERS_ASSERT(dummy);
        return ASRUtils::EXPR(ASR::make_Var_t(al, loc, &dummy->base));
    }

    // The descriptor of the trait bound to a trait parameter: of the bound
    // trait's contract, of the binder it is forwarded to, or the erased
    // entry's descriptor dummy.
    ASR::asr_t *duplicate_TraitDescriptor(ASR::TraitDescriptor_t *x) {
        auto *type = ASRUtils::duplicate_type(al, x->m_type);
        auto *binder = ASRUtils::trait_parameter_binder(x->m_contract);
        if (!binder) {
            return ASR::make_TraitDescriptor_t(al, x->base.base.loc,
                ASRUtils::import_type_declaration(al, x->m_contract, new_scope), type);
        }
        auto bound = type_subs.find(ASRUtils::symbol_name(binder));
        if (bound != type_subs.end() && bound->second.first &&
                ASR::is_a<ASR::TraitDescriptorType_t>(*bound->second.first)) {
            return &erased_descriptor(ASR::down_cast<ASR::TraitDescriptorType_t>(
                bound->second.first)->m_parameter, x->base.base.loc)->base;
        }
        return ASR::make_TraitDescriptor_t(al, x->base.base.loc,
            substitute_trait_parameter_contract(al, x->m_contract, type_subs, new_scope),
            type);
    }

    ASR::asr_t *duplicate_TraitDescriptorName(ASR::TraitDescriptorName_t *x) {
        return ASR::make_TraitDescriptorName_t(al, x->base.base.loc,
            duplicate_expr(x->m_descriptor), x->m_qualified,
            ASRUtils::duplicate_type(al, x->m_type));
    }

    // `type_name{P}()` names the type or trait bound to P. A binder of a
    // still-generic caller, or an erased one, keeps the name deferred.
    ASR::asr_t *duplicate_DeferredTypeName(ASR::DeferredTypeName_t *x) {
        ASR::ttype_t *argument = x->m_type_argument;
        if (ASR::is_a<ASR::TypeParameter_t>(*argument)) {
            auto bound = type_subs.find(
                ASR::down_cast<ASR::TypeParameter_t>(argument)->m_param);
            // An erased entry reads the name from its descriptor dummy (E10).
            if (bound != type_subs.end() && bound->second.first &&
                    ASR::is_a<ASR::TraitDescriptorType_t>(*bound->second.first)) {
                return ASR::make_TraitDescriptorName_t(al, x->base.base.loc,
                    erased_descriptor(ASR::down_cast<ASR::TraitDescriptorType_t>(
                        bound->second.first)->m_parameter, x->base.base.loc), x->m_qualified,
                    ASRUtils::duplicate_type(al, x->m_type));
            }
            if (bound != type_subs.end() && bound->second.first) {
                std::string name = ASRUtils::type_argument_name(bound->second.first,
                    bound->second.second, x->m_qualified);
                if (!name.empty()) {
                    return &ASRUtils::type_name_constant(al, x->base.base.loc, name)->base;
                }
                argument = bound->second.first;
            }
        }
        return ASR::make_DeferredTypeName_t(al, x->base.base.loc,
            ASRUtils::duplicate_type(al, ASRUtils::extract_type(argument)), x->m_qualified,
            ASRUtils::duplicate_type(al, x->m_type));
    }

    ASR::asr_t *duplicate_TraitDeferredPack(ASR::TraitDeferredPack_t *x) {
        auto *payload = duplicate_expr(x->m_payload);
        auto *type = ASRUtils::import_trait_type(al, substitute_trait_parameter_object(
            al, x->m_type, type_subs, new_scope), new_scope);
        auto selected = symbol_subs.find(ASRUtils::trait_deferred_pack_key(*x));
        LCOMPILERS_ASSERT(selected != symbol_subs.end());
        [[maybe_unused]] auto *evidence = ASRUtils::symbol_get_past_external(selected->second);
        auto *actual_type = ASRUtils::expr_type(payload);
        if (ASR::is_a<ASR::TraitImplementation_t>(*evidence)) {
            // A value of a symbolic instance that stays symbolic, by the
            // conformance of its definition, imported into an instance made
            // in another unit.
            return ASR::make_TraitDeferredPack_t(al, x->base.base.loc,
                payload, visible_evidence(selected->second), type);
        }
        if (ASR::is_a<ASR::TypeParameter_t>(*actual_type)) {
            LCOMPILERS_ASSERT(ASR::is_a<ASR::TraitConstraint_t>(*evidence));
            return ASR::make_TraitDeferredPack_t(al, x->base.base.loc,
                payload, selected->second, type);
        }
        if (ASR::is_a<ASR::TraitObjectType_t>(*actual_type)) {
            LCOMPILERS_ASSERT(ASR::is_a<ASR::TraitRuntimeContract_t>(*evidence));
            std::vector<int64_t> mapping;
            [[maybe_unused]] bool implied = ASRUtils::trait_projection_slots(
                *ASRUtils::trait_runtime_contract(actual_type),
                *ASRUtils::trait_runtime_contract(type), mapping);
            LCOMPILERS_ASSERT(implied);
            Vec<ASR::trait_projection_slot_t> slots;
            slots.reserve(al, mapping.size());
            for (auto index : mapping) {
                slots.push_back(al, ASR::trait_projection_slot_t{x->base.base.loc, index});
            }
            return ASR::make_TraitProject_t(al, x->base.base.loc,
                payload, slots.p, slots.size(), type);
        }
        LCOMPILERS_ASSERT(ASR::is_a<ASR::TraitWitness_t>(*evidence));
        return ASR::make_TraitPack_t(al, x->base.base.loc, payload, selected->second, type);
    }

    ASR::symbol_t *instantiate_trait_callee(ASR::symbol_t *symbol) {
        if (!ASRUtils::is_visible_from(symbol, new_scope)) {
            LCOMPILERS_ASSERT(ASR::is_a<ASR::ExternalSymbol_t>(*symbol));
            SymbolInstantiator instance(al, template_scope, new_scope, type_subs,
                symbol_subs, ASRUtils::symbol_name(symbol), symbol);
            symbol = instance.instantiate();
        }
        ADD_ASR_DEPENDENCIES(new_scope, symbol, dependencies);
        return symbol;
    }

    // Selected evidence of the generic's scope, such as the witness of a
    // concrete type of the generic's module packed in its body, imported
    // into an instance made elsewhere. The conformance of a generic type's
    // definition is nested in the type's package.
    ASR::symbol_t *visible_evidence(ASR::symbol_t *symbol) {
        if (!symbol || ASRUtils::is_visible_from(symbol, new_scope)) return symbol;
        ASR::symbol_t *definition = ASRUtils::symbol_get_past_external(symbol);
        ASR::symbol_t *reference = ASRUtils::import_symbol(al, definition, new_scope);
        if (reference == definition && !ASRUtils::is_visible_from(definition, new_scope)) {
            reference = ASRUtils::import_nested_symbol(al, definition, new_scope);
        }
        if (ASR::is_a<ASR::ExternalSymbol_t>(*reference)) {
            ADD_ASR_DEPENDENCIES(new_scope, reference, dependencies);
        }
        return reference;
    }

    ASR::asr_t *duplicate_TraitPack(ASR::TraitPack_t *x) {
        auto *pack = ASR::down_cast2<ASR::TraitPack_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_TraitPack(x));
        pack->m_witness = visible_evidence(pack->m_witness);
        return &pack->base.base;
    }

    ASR::asr_t *duplicate_TraitAssignment(ASR::TraitAssignment_t *x) {
        auto *assignment = ASR::down_cast2<ASR::TraitAssignment_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_TraitAssignment(x));
        if (!assignment->m_witness && ASR::is_a<ASR::TraitDeferredPack_t>(*x->m_value) &&
                ASR::is_a<ASR::TraitPack_t>(*assignment->m_value) &&
                ASR::is_a<ASR::StructType_t>(*ASRUtils::expr_type(
                    ASR::down_cast<ASR::TraitPack_t>(assignment->m_value)->m_payload))) {
            // A value of a symbolic generic type instance, now of a concrete
            // instance, is assigned with its witness like any other value.
            auto *pack = ASR::down_cast<ASR::TraitPack_t>(assignment->m_value);
            assignment->m_value = pack->m_payload;
            assignment->m_witness = pack->m_witness;
        }
        assignment->m_witness = visible_evidence(assignment->m_witness);
        return &assignment->base.base;
    }

    ASR::asr_t *duplicate_Allocate(ASR::Allocate_t *x) {
        auto *alloc = ASR::down_cast2<ASR::Allocate_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_Allocate(x));
        for (size_t i = 0; i < alloc->n_args; i++) {
            auto &arg = alloc->m_args[i];
            if (!arg.m_sym_subclass) continue;
            ASR::symbol_t *sub = ASRUtils::symbol_get_past_external(arg.m_sym_subclass);
            std::string name = ASRUtils::symbol_name(sub);
            if (ASR::symbol_t *local_type = instantiated_local_type(sub)) {
                arg.m_sym_subclass = local_type;
            } else if (symbol_subs.find(name) != symbol_subs.end()) {
                arg.m_sym_subclass = visible_evidence(symbol_subs[name]);
            } else if (ASR::symbol_t *owner = ASRUtils::get_asr_owner(sub);
                    owner && ASR::is_a<ASR::Template_t>(*owner)) {
                SymbolTable *sub_scope = ASRUtils::symbol_parent_symtab(sub);
                SymbolTable *o = old_scope;
                SymbolTable *n = new_scope;
                while (o != nullptr && n != nullptr && o != sub_scope) {
                    o = o->parent;
                    n = n->parent;
                }
                if (o == sub_scope && n != nullptr) {
                    std::string new_name = n->get_unique_name("__asr_" + name, false);
                    SymbolInstantiator t_i(al, template_scope, n,
                        type_subs, symbol_subs, new_name, sub);
                    ASR::symbol_t *inst_sub = t_i.instantiate();
                    BodyInstantiator t_b(al, template_scope, type_subs, symbol_subs,
                        inst_sub, sub, instantiated_bodies);
                    t_b.instantiate();
                    arg.m_sym_subclass = visible_evidence(inst_sub);
                } else {
                    arg.m_sym_subclass = visible_evidence(arg.m_sym_subclass);
                }
            } else {
                arg.m_sym_subclass = visible_evidence(arg.m_sym_subclass);
            }
            if (arg.m_type && ASR::is_a<ASR::StructType_t>(*arg.m_type)) {
                auto *s = ASR::down_cast<ASR::StructType_t>(arg.m_type);
                arg.m_type = ASRUtils::import_trait_type(al,
                    ASRUtils::make_StructType_t_util(al, s->base.base.loc,
                        arg.m_sym_subclass, s->m_is_cstruct), new_scope);
            }
        }
        if (alloc->n_args == 1 && !alloc->m_source &&
                !alloc->m_stat && !alloc->m_errmsg &&
                !alloc->m_args[0].m_sym_subclass &&
                ASRUtils::is_trait_array_owner(ASRUtils::expr_type(alloc->m_args[0].m_a))) {
            return ASR::make_TraitArrayAllocate_t(al, alloc->base.base.loc,
                alloc->m_args[0].m_a, alloc->m_args[0].m_dims,
                alloc->m_args[0].n_dims, nullptr, nullptr);
        }
        return &alloc->base.base;
    }

    ASR::asr_t *duplicate_TraitAllocate(ASR::TraitAllocate_t *x) {
        auto *allocate = ASR::down_cast2<ASR::TraitAllocate_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_TraitAllocate(x));
        allocate->m_witness = visible_evidence(allocate->m_witness);
        allocate->m_type_declaration = visible_evidence(allocate->m_type_declaration);
        return &allocate->base.base;
    }

    ASR::asr_t *duplicate_TraitFunctionCall(ASR::TraitFunctionCall_t *x) {
        auto *call = ASR::down_cast2<ASR::TraitFunctionCall_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_TraitFunctionCall(x));
        call->m_name = instantiate_trait_callee(x->m_name);
        return &call->base.base;
    }

    // The dictionary dummy that describes erased parameter `parameter` in the
    // procedure whose body is being instantiated.
    ASR::expr_t *erased_dictionary(const std::string &parameter, const Location &loc) {
        ASR::Function_t *owner = ASRUtils::trait_erased_owner(new_scope);
        ASR::Variable_t *dummy = owner ? ASRUtils::trait_dictionary_dummy(*owner, parameter)
            : nullptr;
        LCOMPILERS_ASSERT(dummy);
        return ASRUtils::EXPR(ASR::make_Var_t(al, loc, &dummy->base));
    }

    // The erased parameter of a dictionary binder, by the binder's name.
    std::string erased_parameter(const std::string &binder) {
        auto type = type_subs.find(binder);
        LCOMPILERS_ASSERT(type != type_subs.end() && type->second.first &&
            ASR::is_a<ASR::TraitErasedType_t>(*type->second.first));
        return ASR::down_cast<ASR::TraitErasedType_t>(type->second.first)->m_parameter;
    }

    // A requirement of a dictionary binder is called through the slot of
    // the binder's dictionary, which is passed first.
    Vec<ASR::call_arg_t> dictionary_call_args(const std::string &requirement,
            Vec<ASR::call_arg_t> &args, const Location &loc) {
        auto binder = symbol_subs.find(ASRUtils::trait_dictionary_binder_key(requirement));
        LCOMPILERS_ASSERT(binder != symbol_subs.end());
        Vec<ASR::call_arg_t> call_args;
        call_args.reserve(al, args.size() + 1);
        call_args.push_back(al, ASR::call_arg_t{loc, erased_dictionary(
            erased_parameter(ASRUtils::symbol_name(binder->second)), loc)});
        for (size_t i = 0; i < args.size(); i++) call_args.push_back(al, args[i]);
        return call_args;
    }

    size_t dictionary_slot(ASR::Function_t &interface) {
        auto *contract = ASR::down_cast<ASR::TraitDictionaryContract_t>(
            ASRUtils::get_asr_owner(&interface.base));
        for (size_t i = 0; i < contract->n_slots; i++) {
            if (ASRUtils::symbol_get_past_external(contract->m_slots[i].m_procedure) ==
                    &interface.base) return i;
        }
        LCOMPILERS_ASSERT(false);
        return contract->n_slots;
    }

    // A call of a procedure with trailing dictionary dummies, made in an
    // erased body, passes the caller's dictionaries of the same parameters.
    void append_dictionary_actuals(ASR::symbol_t *callee, Vec<ASR::call_arg_t> &args,
            const Location &loc) {
        ASR::symbol_t *definition = ASRUtils::symbol_get_past_external(callee);
        if (!definition || !ASR::is_a<ASR::Function_t>(*definition)) return;
        auto *function = ASR::down_cast<ASR::Function_t>(definition);
        if (args.size() >= function->n_args) return;
        // A parameter, and whether it is a trait parameter's descriptor.
        std::vector<std::pair<std::string, bool>> parameters;
        for (size_t i = args.size(); i < function->n_args; i++) {
            auto *dummy = ASRUtils::get_variable_from_symbol(ASRUtils::symbol_get_past_external(
                ASR::down_cast<ASR::Var_t>(function->m_args[i])->m_v));
            if (dummy && ASRUtils::trait_descriptor_parameter(*dummy)) {
                parameters.push_back({ASRUtils::trait_descriptor_parameter(*dummy), true});
                continue;
            }
            if (!dummy || !ASR::is_a<ASR::TraitDictionaryType_t>(*dummy->m_type) ||
                    !ASR::down_cast<ASR::TraitDictionaryType_t>(dummy->m_type)->m_parameter) {
                return;
            }
            parameters.push_back({ASR::down_cast<ASR::TraitDictionaryType_t>(
                dummy->m_type)->m_parameter, false});
        }
        for (auto &parameter : parameters) {
            args.push_back(al, ASR::call_arg_t{loc, parameter.second
                ? erased_descriptor(parameter.first, loc)
                : erased_dictionary(parameter.first, loc)});
        }
    }

    // The dictionary of a binder: the conformance's selected for a concrete
    // type argument, the caller's still-deferred one when forwarded, or the
    // erased procedure's own dummy.
    ASR::asr_t *duplicate_TraitDeferredDictionary(ASR::TraitDeferredDictionary_t *x) {
        auto selected = symbol_subs.find(ASRUtils::trait_deferred_dictionary_key(*x));
        LCOMPILERS_ASSERT(selected != symbol_subs.end());
        auto *type = ASRUtils::import_trait_type(al, x->m_type, new_scope);
        auto *evidence = ASRUtils::symbol_get_past_external(selected->second);
        if (ASR::is_a<ASR::TraitConstraint_t>(*evidence)) {
            return ASR::make_TraitDeferredDictionary_t(al, x->base.base.loc,
                selected->second, type);
        }
        if (ASR::is_a<ASR::TraitDictionary_t>(*evidence)) {
            ASR::symbol_t *reference = selected->second;
            if (!ASRUtils::is_visible_from(reference, new_scope)) {
                reference = ASRUtils::import_type_declaration(al, evidence, new_scope);
            }
            return ASR::make_TraitDictionaryValue_t(al, x->base.base.loc, reference,
                ASRUtils::TYPE(ASR::make_TraitDictionaryType_t(al, x->base.base.loc,
                    ASR::down_cast<ASR::TraitDictionaryType_t>(type)->m_contract, nullptr)));
        }
        LCOMPILERS_ASSERT(ASR::is_a<ASR::Variable_t>(*evidence));
        return &erased_dictionary(erased_parameter(ASRUtils::symbol_name(evidence)),
            x->base.base.loc)->base;
    }

    ASR::asr_t *duplicate_TraitSubroutineCall(ASR::TraitSubroutineCall_t *x) {
        auto *call = ASR::down_cast2<ASR::TraitSubroutineCall_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_TraitSubroutineCall(x));
        call->m_name = instantiate_trait_callee(x->m_name);
        return &call->base.base;
    }

    // Substituted closed type arguments select their member slot; binders of
    // a still-generic caller keep the call deferred.
    ASR::asr_t *duplicate_TraitDeferredCall(ASR::TraitDeferredCall_t *x) {
        auto *call = ASR::down_cast2<ASR::TraitDeferredCall_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_TraitDeferredCall(x));
        for (size_t i = 0; i < call->n_type_arguments; i++) {
            if (ASR::is_a<ASR::TypeParameter_t>(*call->m_type_arguments[i])) {
                return &call->base.base;
            }
        }
        auto *contract = ASRUtils::trait_runtime_contract(
            ASRUtils::expr_type(call->m_args[0].m_value));
        size_t slot = ASRUtils::trait_member_slot(*contract, call->m_family,
            call->m_type_arguments, call->n_type_arguments);
        LCOMPILERS_ASSERT(slot < contract->n_slots);
        auto *origin = ASRUtils::symbol_get_past_external(
            contract->m_slots[slot].m_origins[0]);
        auto *callee = ASRUtils::import_trait_slot(al, *contract, slot, new_scope,
            ASRUtils::symbol_name(origin), x->base.base.loc);
        ADD_ASR_DEPENDENCIES(new_scope, callee, dependencies);
        auto *result = ASRUtils::expr_type(
            ASRUtils::trait_method_function(contract->m_slots[slot].m_procedure)->m_return_var);
        auto *selected = ASR::down_cast2<ASR::FunctionCall_t>(ASRUtils::make_FunctionCall_t_util(
            al, x->base.base.loc, callee, nullptr, call->m_args, call->n_args,
            ASRUtils::duplicate_type(al, result), nullptr, nullptr, new_scope, dependencies));
        return ASR::make_TraitFunctionCall_t(al, x->base.base.loc, callee, slot,
            selected->m_args, selected->n_args, selected->m_type);
    }

    ASR::asr_t *duplicate_TraitDeferredSubroutineCall(ASR::TraitDeferredSubroutineCall_t *x) {
        auto *call = ASR::down_cast2<ASR::TraitDeferredSubroutineCall_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_TraitDeferredSubroutineCall(x));
        for (size_t i = 0; i < call->n_type_arguments; i++) {
            if (ASR::is_a<ASR::TypeParameter_t>(*call->m_type_arguments[i])) {
                return &call->base.base;
            }
        }
        auto *contract = ASRUtils::trait_runtime_contract(
            ASRUtils::expr_type(call->m_args[0].m_value));
        size_t slot = ASRUtils::trait_member_slot(*contract, call->m_family,
            call->m_type_arguments, call->n_type_arguments);
        LCOMPILERS_ASSERT(slot < contract->n_slots);
        auto *origin = ASRUtils::symbol_get_past_external(
            contract->m_slots[slot].m_origins[0]);
        auto *callee = ASRUtils::import_trait_slot(al, *contract, slot, new_scope,
            ASRUtils::symbol_name(origin), x->base.base.loc);
        ADD_ASR_DEPENDENCIES(new_scope, callee, dependencies);
        ASR::stmt_t *cast = nullptr;
        auto *selected = ASR::down_cast2<ASR::SubroutineCall_t>(ASRUtils::make_SubroutineCall_t_util(
            al, x->base.base.loc, callee, nullptr, call->m_args, call->n_args,
            nullptr, &cast, false, new_scope, dependencies));
        LCOMPILERS_ASSERT(!cast);
        return ASR::make_TraitSubroutineCall_t(al, x->base.base.loc, callee, slot,
            selected->m_args, selected->n_args);
    }

    // A binding of a generic definition that a call names through an object
    // of an instance becomes the binding of the instance or of its nearest
    // ancestor that has one, such as the parent instance of an extension
    // (TD-45); nullptr for any other call.
    ASR::symbol_t *instance_binding(ASR::expr_t *dt, ASR::symbol_t *name,
            const Location &loc) {
        ASR::symbol_t *binding = name ? ASRUtils::symbol_get_past_external(name) : nullptr;
        if (!dt || !binding || !ASR::is_a<ASR::StructMethodDeclaration_t>(*binding) ||
                !ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(ASRUtils::expr_type(dt)))) {
            return nullptr;
        }
        ASR::symbol_t *owner = ASRUtils::get_asr_owner(binding);
        if (!owner || !ASR::is_a<ASR::Struct_t>(*owner) ||
                (!ASRUtils::generic_type_definition_metadata(*ASR::down_cast<ASR::Struct_t>(owner)) &&
                 !ASRUtils::is_symbolic_generic_instance(*ASR::down_cast<ASR::Struct_t>(owner)))) {
            return nullptr;
        }
        ASR::symbol_t *declared = ASRUtils::get_struct_sym_from_struct_expr(dt);
        declared = declared ? ASRUtils::symbol_get_past_external(declared) : nullptr;
        if (!declared || !ASR::is_a<ASR::Struct_t>(*declared) ||
                !ASRUtils::generic_type_instance(*ASR::down_cast<ASR::Struct_t>(declared))) {
            return nullptr;
        }
        std::string binding_name = ASRUtils::symbol_name(binding);
        std::set<ASR::symbol_t*> seen;
        for (ASR::symbol_t *type = declared;
                type && ASR::is_a<ASR::Struct_t>(*type) && seen.insert(type).second;
                type = ASR::down_cast<ASR::Struct_t>(type)->m_parent
                    ? ASRUtils::symbol_get_past_external(
                        ASR::down_cast<ASR::Struct_t>(type)->m_parent) : nullptr) {
            auto *own = ASR::down_cast<ASR::Struct_t>(type)->m_symtab->get_symbol(binding_name);
            if (own && ASR::is_a<ASR::StructMethodDeclaration_t>(*own)) {
                if (own == binding) return nullptr;
                ASR::symbol_t *callee = ASRUtils::import_class_procedure(al, loc, own,
                    new_scope);
                // The copy's signature was instantiated before the instance
                // had bindings, which left the import without its target.
                if (ASR::is_a<ASR::ExternalSymbol_t>(*callee) &&
                        !ASR::down_cast<ASR::ExternalSymbol_t>(callee)->m_external) {
                    ASR::down_cast<ASR::ExternalSymbol_t>(callee)->m_external = own;
                }
                if (ASR::is_a<ASR::ExternalSymbol_t>(*callee)) {
                    ADD_ASR_DEPENDENCIES(new_scope, callee, dependencies);
                }
                return callee;
            }
        }
        return nullptr;
    }

    // Substituted closed type arguments select the member slot of the
    // binding in the dynamic type's binding table; binders of a still-generic
    // caller keep the call deferred.
    ASR::asr_t *duplicate_DeferredMethodCall(ASR::DeferredMethodCall_t *x) {
        auto *call = ASR::down_cast2<ASR::DeferredMethodCall_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_DeferredMethodCall(x));
        const Location &loc = x->base.base.loc;
        auto *binding = ASR::down_cast<ASR::StructMethodDeclaration_t>(
            ASRUtils::symbol_get_past_external(x->m_name));
        // In a copy of a generic type's method, the binding is the instance's.
        ASR::symbol_t *declared = ASRUtils::get_struct_sym_from_struct_expr(call->m_dt);
        std::set<ASR::symbol_t*> seen;
        for (ASR::symbol_t *type = declared ? ASRUtils::symbol_get_past_external(declared)
                    : nullptr;
                type && ASR::is_a<ASR::Struct_t>(*type) && seen.insert(type).second;
                type = ASR::down_cast<ASR::Struct_t>(type)->m_parent
                    ? ASRUtils::symbol_get_past_external(
                        ASR::down_cast<ASR::Struct_t>(type)->m_parent) : nullptr) {
            auto *own = ASR::down_cast<ASR::Struct_t>(type)->m_symtab->get_symbol(
                binding->m_name);
            if (own && ASR::is_a<ASR::StructMethodDeclaration_t>(*own)) {
                binding = ASR::down_cast<ASR::StructMethodDeclaration_t>(own);
                break;
            }
        }
        // An open slot takes the dictionaries the call already passes.
        auto *open_slot = ASRUtils::binding_member_tuples(*binding).empty()
            ? ASRUtils::open_slot_binding(declared, binding->m_name) : nullptr;
        bool deferred = !open_slot && !ASRUtils::member_slot_binding(declared,
            binding->m_name, 0);
        for (size_t i = 0; i < call->n_type_arguments; i++) {
            deferred |= ASR::is_a<ASR::TypeParameter_t>(*call->m_type_arguments[i]);
        }
        if (deferred) {
            call->m_name = ASRUtils::import_binding(al, loc, &binding->base, new_scope);
            // A binding of an instance of the same unit is not an import.
            if (ASR::is_a<ASR::ExternalSymbol_t>(*call->m_name)) {
                ADD_ASR_DEPENDENCIES(new_scope, call->m_name, dependencies);
            }
            return &call->base.base;
        }
        for (size_t i = 0; i < call->n_type_arguments; i++) {
            if (ASR::is_a<ASR::TypeParameter_t>(*call->m_type_arguments[i])) {
                call->m_name = ASRUtils::import_class_procedure(al, loc, &binding->base,
                    new_scope);
                ADD_ASR_DEPENDENCIES(new_scope, call->m_name, dependencies);
                return &call->base.base;
            }
        }
        if (open_slot) {
            auto *callee = ASRUtils::import_class_procedure(al, loc, &open_slot->base,
                new_scope);
            if (ASR::is_a<ASR::ExternalSymbol_t>(*callee)) {
                ADD_ASR_DEPENDENCIES(new_scope, callee, dependencies);
            }
            return ASRUtils::make_FunctionCall_t_util(al, loc, callee, nullptr, call->m_args,
                call->n_args, call->m_type, nullptr, call->m_dt);
        }
        size_t index = ASRUtils::binding_member_index(*binding, call->m_type_arguments,
            call->n_type_arguments);
        auto *slot = ASRUtils::member_slot_binding(
            ASRUtils::get_struct_sym_from_struct_expr(call->m_dt), binding->m_name, index);
        LCOMPILERS_ASSERT(slot);
        auto *entry = ASR::down_cast<ASR::Function_t>(
            ASRUtils::symbol_get_past_external(slot->m_proc));
        auto *callee = ASRUtils::import_class_procedure(al, loc, &slot->base, new_scope);
        if (ASR::is_a<ASR::ExternalSymbol_t>(*callee)) {
            ADD_ASR_DEPENDENCIES(new_scope, callee, dependencies);
        }
        return ASRUtils::make_FunctionCall_t_util(al, loc, callee, nullptr, call->m_args,
            call->n_args, ASRUtils::duplicate_type(al, ASRUtils::expr_type(entry->m_return_var)),
            nullptr, call->m_dt);
    }

    ASR::asr_t* duplicate_FunctionCall(ASR::FunctionCall_t* x) {
        Vec<ASR::call_arg_t> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            ASR::call_arg_t new_arg;
            new_arg.loc = x->m_args[i].loc;
            new_arg.m_value = duplicate_expr(x->m_args[i].m_value);
            args.push_back(al, new_arg);
        }

        ASR::ttype_t* type = substitute_type(&x->base, x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        ASR::expr_t* dt = duplicate_expr(x->m_dt);
        if (dt && type && !ASRUtils::is_allocatable(type) &&
                ASRUtils::is_unlimited_polymorphic_type(type)) {
            ASR::ttype_t *dt_type = ASRUtils::type_get_past_pointer(ASRUtils::expr_type(dt));
            if (dt_type && ASR::is_a<ASR::FunctionType_t>(*dt_type)) {
                auto *ret = ASR::down_cast<ASR::FunctionType_t>(dt_type)->m_return_var_type;
                if (ret && ASRUtils::is_allocatable(ret) &&
                        ASRUtils::is_unlimited_polymorphic_type(
                            ASRUtils::type_get_past_allocatable(ret))) {
                    type = ASRUtils::duplicate_type(al, ret);
                }
            }
        }
        if (ASR::symbol_t *binding = instance_binding(dt, x->m_name, x->base.base.loc)) {
            return ASRUtils::make_FunctionCall_t_util(al, x->base.base.loc, binding,
                nullptr, args.p, args.size(), type, value, dt);
        }

        std::string call_name = ASRUtils::symbol_name(x->m_name);
        ASR::symbol_t* name = new_scope->resolve_symbol(call_name);

        // requirement function
        if (symbol_subs.find(call_name) != symbol_subs.end()) {
            name = symbol_subs[call_name];

            if (ASR::Function_t *interface = trait_dictionary_slot_interface(name)) {
                Vec<ASR::call_arg_t> call_args = dictionary_call_args(call_name, args,
                    x->base.base.loc);
                return ASR::make_TraitFunctionCall_t(al, x->base.base.loc,
                    instantiate_trait_callee(name), dictionary_slot(*interface),
                    call_args.p, call_args.size(), type);
            }

            if (ASRUtils::symbol_parent_symtab(name)->get_counter() != new_scope->get_counter()) {
                std::string sym_name = ASRUtils::symbol_name(name);
                ASR::symbol_t* scoped_sym = new_scope->resolve_symbol(sym_name);
                name = scoped_sym;
            }
        }

        // function call found in body that needs to be instantiated
        if (name == nullptr) {
            ASR::symbol_t* nested_sym = ASRUtils::symbol_symtab(sym)->resolve_symbol(call_name);
            SymbolTable* target_scope = ASRUtils::symbol_parent_symtab(new_sym);
            ASR::symbol_t* nested_def = nested_sym ? ASRUtils::symbol_get_past_external(nested_sym) : nullptr;
            ASR::symbol_t* nested_owner = nested_def ? ASRUtils::get_asr_owner(nested_def) : nullptr;
            if (nested_def && nested_owner && ASR::is_a<ASR::Module_t>(*nested_owner) &&
                    !is_template_procedure(nested_def)) {
                name = ASRUtils::import_symbol(al, nested_def, target_scope,
                    ASR::accessType::Private);
                symbol_subs[call_name] = name;
            } else {
                std::string nested_sym_name = target_scope->get_unique_name("__asr_" + call_name, false);

                SymbolInstantiator t_i(al, template_scope, target_scope, type_subs, symbol_subs, nested_sym_name, nested_sym);
                name = t_i.instantiate();
                symbol_subs[call_name] = name;

                BodyInstantiator t_b(al, template_scope, type_subs, symbol_subs, name, nested_sym,
                    instantiated_bodies);
                t_b.instantiate();
            }
        }

        if (ASRUtils::symbol_parent_symtab(name)->get_counter() != new_scope->get_counter()
                && !ASR::is_a<ASR::ExternalSymbol_t>(*name)) {
            ADD_ASR_DEPENDENCIES(new_scope, name, dependencies);
        }

        append_dictionary_actuals(name, args, x->base.base.loc);
        // A call made by its own name must keep naming the instantiated
        // procedure, not the template's.
        ASR::symbol_t* original_name = x->m_original_name == x->m_name
            ? name : instantiate_original_name(x->m_original_name, name);
        return ASRUtils::make_FunctionCall_t_util(al, x->base.base.loc, name,
            original_name, args.p, args.size(), type, value, dt);
    }

    ASR::asr_t* duplicate_SubroutineCall(ASR::SubroutineCall_t* x) {
        Vec<ASR::call_arg_t> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            ASR::call_arg_t new_arg;
            new_arg.loc = x->m_args[i].loc;
            new_arg.m_value = duplicate_expr(x->m_args[i].m_value);
            args.push_back(al, new_arg);
        }

        ASR::expr_t* dt = duplicate_expr(x->m_dt);
        if (ASR::symbol_t *binding = instance_binding(dt, x->m_name, x->base.base.loc)) {
            return ASRUtils::make_SubroutineCall_t_util(al, x->base.base.loc, binding,
                nullptr, args.p, args.size(), dt, nullptr, false);
        }

        std::string call_name = ASRUtils::symbol_name(x->m_name);
        ASR::symbol_t* name = new_scope->resolve_symbol(call_name);

        // requirement function
        if (symbol_subs.find(call_name) != symbol_subs.end()) {
            name = symbol_subs[call_name];

            if (ASR::Function_t *interface = trait_dictionary_slot_interface(name)) {
                Vec<ASR::call_arg_t> call_args = dictionary_call_args(call_name, args,
                    x->base.base.loc);
                return ASR::make_TraitSubroutineCall_t(al, x->base.base.loc,
                    instantiate_trait_callee(name), dictionary_slot(*interface),
                    call_args.p, call_args.size());
            }

            // A sibling's import needs rebinding, but a visible procedure
            // argument must keep its identity even when its name is shadowed.
            if (!ASRUtils::is_visible_from(name, new_scope)) {
                ASR::symbol_t* definition = ASRUtils::symbol_get_past_external(name);
                ASR::symbol_t* scoped_sym = new_scope->resolve_symbol(ASRUtils::symbol_name(name));
                if (ASRUtils::symbol_get_past_external(scoped_sym) == definition) {
                    name = scoped_sym;
                } else if (ASRUtils::is_visible_from(definition, new_scope)) {
                    name = definition;
                } else if (ASR::is_a<ASR::ExternalSymbol_t>(*name)) {
                    ASRUtils::SymbolDuplicator duplicator(al);
                    ASR::ExternalSymbol_t* imported = ASR::down_cast<ASR::ExternalSymbol_t>(
                        duplicator.duplicate_ExternalSymbol(
                            ASR::down_cast<ASR::ExternalSymbol_t>(name), new_scope));
                    std::string local_name = new_scope->get_unique_name(imported->m_name);
                    imported->m_name = s2c(al, local_name);
                    name = &imported->base;
                    new_scope->add_symbol(local_name, name);
                }
            }
        }

        // function call found in body that needs to be instantiated
        if (name == nullptr) {
            ASR::symbol_t* nested_sym = ASRUtils::symbol_symtab(sym)->resolve_symbol(call_name);
            SymbolTable* target_scope = ASRUtils::symbol_parent_symtab(new_sym);
            ASR::symbol_t* nested_def = nested_sym ? ASRUtils::symbol_get_past_external(nested_sym) : nullptr;
            ASR::symbol_t* nested_owner = nested_def ? ASRUtils::get_asr_owner(nested_def) : nullptr;
            if (nested_def && nested_owner && ASR::is_a<ASR::Module_t>(*nested_owner) &&
                    !is_template_procedure(nested_def)) {
                name = ASRUtils::import_symbol(al, nested_def, target_scope,
                    ASR::accessType::Private);
                symbol_subs[call_name] = name;
            } else {
                std::string nested_sym_name = target_scope->get_unique_name("__asr_" + call_name, false);

                SymbolInstantiator t_i(al, template_scope, target_scope, type_subs, symbol_subs, nested_sym_name, nested_sym);
                name = t_i.instantiate();
                symbol_subs[call_name] = name;

                BodyInstantiator t_b(al, template_scope, type_subs, symbol_subs, name, nested_sym,
                    instantiated_bodies);
                t_b.instantiate();
            }
        }

        if (ASRUtils::symbol_parent_symtab(name)->get_counter() != new_scope->get_counter()
                && !ASR::is_a<ASR::ExternalSymbol_t>(*name)) {
            ADD_ASR_DEPENDENCIES(new_scope, name, dependencies);
        }

        append_dictionary_actuals(name, args, x->base.base.loc);
        ASR::symbol_t* original_name = x->m_original_name == x->m_name
            ? name : instantiate_original_name(x->m_original_name, name);
        return ASRUtils::make_SubroutineCall_t_util(al, x->base.base.loc, name,
            original_name, args.p, args.size(), dt, nullptr, false);
    }

    ASR::asr_t* duplicate_DoLoop(ASR::DoLoop_t *x) {
        Vec<ASR::stmt_t*> m_body;
        m_body.reserve(al, x->n_body);
        for (size_t i=0; i<x->n_body; i++) {
            m_body.push_back(al, duplicate_stmt(x->m_body[i]));
        }
        ASR::do_loop_head_t head;
        head.m_v = duplicate_expr(x->m_head.m_v);
        head.m_start = duplicate_expr(x->m_head.m_start);
        head.m_end = duplicate_expr(x->m_head.m_end);
        head.m_increment = duplicate_expr(x->m_head.m_increment);
        head.loc = x->m_head.m_v->base.loc;
        return ASRUtils::make_DoLoop_t_util(al, x->base.base.loc, x->m_name, head, m_body.p, x->n_body, x->m_orelse, x->n_orelse);
    }

    ASR::asr_t* duplicate_ArrayItem(ASR::ArrayItem_t *x) {
        ASR::expr_t *m_v = duplicate_expr(x->m_v);
        ASR::expr_t *m_value = duplicate_expr(x->m_value);

        Vec<ASR::array_index_t> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            args.push_back(al, duplicate_array_index(x->m_args[i]));
        }

        ASR::ttype_t *type = substitute_type(&x->base, x->m_type);

        return ASRUtils::make_ArrayItem_t_util(al, x->base.base.loc, m_v, args.p, x->n_args,
            ASRUtils::type_get_past_pointer(
                ASRUtils::type_get_past_allocatable(type)), x->m_storage_format, m_value);
    }

    ASR::asr_t* duplicate_ArrayConstant(ASR::ArrayConstant_t *x) {
        Vec<ASR::expr_t*> m_args;
        m_args.reserve(al,ASRUtils::get_fixed_size_of_array(x->m_type));
        for (size_t i = 0; i < (size_t) ASRUtils::get_fixed_size_of_array(x->m_type); i++) {
            m_args.push_back(al, self().duplicate_expr(ASRUtils::fetch_ArrayConstant_value(al, x, i)));
        }
        ASR::ttype_t* m_type = substitute_type(&x->base, x->m_type);
        ASR::asr_t* result = ASRUtils::make_ArrayConstructor_t_util(al, x->base.base.loc, m_args.p, ASRUtils::get_fixed_size_of_array(x->m_type), m_type, x->m_storage_format);
        // The constant built above is rank 1; keep the shape of the original,
        // e.g. the rank 2 value of reshape([1, 2, 3, 4], [2, 2]).
        ASR::expr_t* result_expr = ASRUtils::EXPR(result);
        if (ASR::is_a<ASR::ArrayConstant_t>(*result_expr)) {
            ASR::down_cast<ASR::ArrayConstant_t>(result_expr)->m_type = m_type;
        }
        return result;
    }

    ASR::asr_t* duplicate_ArrayPhysicalCast(ASR::ArrayPhysicalCast_t *x) {
        ASR::expr_t *arg = duplicate_expr(x->m_arg);
        ASR::ttype_t *ttype = substitute_type(&x->base, x->m_type);
        if (ASR::is_a<ASR::Array_t>(*ttype)) {
            ASR::Array_t *arr_type = ASR::down_cast<ASR::Array_t>(ttype);
            if (arr_type->m_physical_type != x->m_new) {
                ttype = ASRUtils::duplicate_type(al, ttype, nullptr, x->m_new, true);
            }
        }
        ASR::expr_t *value = duplicate_expr(x->m_value);
        // The instantiated argument may have a different physical type
        // than in the template (e.g. a FixedSizeArray once a deferred
        // constant bound is known), so the cast must start from it.
        ASR::array_physical_typeType old_phys = x->m_old;
        if (ASRUtils::is_array(ASRUtils::expr_type(arg))) {
            old_phys = ASRUtils::extract_physical_type(ASRUtils::expr_type(arg));
        }
        return ASRUtils::make_ArrayPhysicalCast_t_util(al, x->base.base.loc,
            arg, old_phys, x->m_new, ttype, value);
    }

    ASR::asr_t* duplicate_ArraySection(ASR::ArraySection_t *x) {
        ASR::expr_t *v = duplicate_expr(x->m_v);

        Vec<ASR::array_index_t> args;
        args.reserve(al, x->n_args);
        for (size_t i=0; i<x->n_args; i++) {
            args.push_back(al, duplicate_array_index(x->m_args[i]));
        }

        ASR::ttype_t *ttype = substitute_type(&x->base, x->m_type);
        ASR::expr_t *value = duplicate_expr(x->m_value);

        return ASR::make_ArraySection_t(al, x->base.base.loc,
            v, args.p, args.size(), ttype, value);
    }

    ASR::asr_t* duplicate_ArrayBroadcast(ASR::ArrayBroadcast_t *x) {
        ASR::expr_t *array = duplicate_expr(x->m_array);
        ASR::expr_t *shape = duplicate_expr(x->m_shape);
        ASR::ttype_t *ttype = substitute_type(&x->base, x->m_type);
        ASR::expr_t *value = duplicate_expr(x->m_value);
        return ASR::make_ArrayBroadcast_t(al, x->base.base.loc,
            array, shape, ttype, value);
    }

    // A structure constructor of the generic definition being specialized,
    // in one of its own procedures, constructs the instance that the
    // procedure is copied for. The instance records the definition it
    // specializes; a constructor of any other type keeps its type, also one
    // whose name is the definition's, such as a type renamed on `use`.
    ASR::asr_t* generic_instance_struct_constructor(ASR::StructConstructor_t *x) {
        ASR::StructConstructor_t *copy = ASR::down_cast2<ASR::StructConstructor_t>(
            BaseExprStmtDuplicator::duplicate_StructConstructor(x));
        ASR::symbol_t *type = ASRUtils::symbol_get_past_external(x->m_dt_sym);
        auto candidate = symbol_subs.find(ASRUtils::symbol_name(type));
        if (candidate == symbol_subs.end() || !ASR::is_a<ASR::StructType_t>(*x->m_type)) {
            return &copy->base.base;
        }
        ASR::symbol_t *target = ASRUtils::symbol_get_past_external(candidate->second);
        ASR::GenericTypeInstance_t *instance = ASR::is_a<ASR::Struct_t>(*target)
            ? ASRUtils::generic_type_instance(*ASR::down_cast<ASR::Struct_t>(target))
            : nullptr;
        // A symbolic instance of the generic procedure being instantiated
        // becomes the instance of the bound type arguments.
        bool symbolic = ASR::is_a<ASR::Struct_t>(*type) &&
            ASRUtils::is_symbolic_generic_instance(*ASR::down_cast<ASR::Struct_t>(type));
        if (instance && (symbolic ||
                &ASRUtils::generic_instance_definition(*instance)->base == type)) {
            copy->m_dt_sym = candidate->second;
            copy->m_type = ASRUtils::import_trait_type(al, ASRUtils::make_StructType_t_util(
                al, x->base.base.loc, candidate->second,
                ASR::down_cast<ASR::StructType_t>(x->m_type)->m_is_cstruct), new_scope);
            auto *target_struct = ASR::down_cast<ASR::Struct_t>(target);
            if (target_struct->n_members > copy->n_args) {
                // Append runtime trait descriptors for hidden descriptor components
                // of an erased generic derived type (e.g. Factory1{T1,U}).
                ASR::GenericTypeInstance_t *sym_meta = symbolic
                    ? ASRUtils::generic_type_instance(*ASR::down_cast<ASR::Struct_t>(type))
                    : nullptr;
                Vec<ASR::call_arg_t> extended;
                extended.reserve(al, target_struct->n_members);
                for (size_t i = 0; i < copy->n_args; i++) {
                    extended.push_back(al, copy->m_args[i]);
                }
                size_t desc_idx = 0;
                for (size_t i = copy->n_args; i < target_struct->n_members; i++) {
                    ASR::symbol_t *member = target_struct->m_symtab->get_symbol(
                        target_struct->m_members[i]);
                    auto *desc_var = member ? ASRUtils::trait_descriptor_variable(member)
                        : nullptr;
                    if (!desc_var) break;
                    std::string param = ASRUtils::trait_descriptor_parameter(*desc_var);
                    // Map the generic type's trait parameter to the caller's
                    // erased trait parameter name when symbolic metadata exists.
                    if (sym_meta) {
                        size_t seen = 0;
                        for (size_t j = 0; j < instance->n_arguments &&
                                j < sym_meta->n_arguments; j++) {
                            if (!instance->m_arguments[j].m_type ||
                                    !ASR::is_a<ASR::TraitDescriptorType_t>(
                                        *instance->m_arguments[j].m_type)) continue;
                            if (seen == desc_idx) {
                                if (sym_meta->m_arguments[j].m_type &&
                                        ASR::is_a<ASR::TypeParameter_t>(
                                            *sym_meta->m_arguments[j].m_type)) {
                                    std::string caller_p = ASR::down_cast<ASR::TypeParameter_t>(
                                        sym_meta->m_arguments[j].m_type)->m_param;
                                    auto bound = type_subs.find(caller_p);
                                    if (bound != type_subs.end() && bound->second.first &&
                                            ASR::is_a<ASR::TraitDescriptorType_t>(
                                                *bound->second.first)) {
                                        param = ASR::down_cast<ASR::TraitDescriptorType_t>(
                                            bound->second.first)->m_parameter;
                                    }
                                }
                                break;
                            }
                            seen++;
                        }
                    }
                    extended.push_back(al, ASR::call_arg_t{x->base.base.loc,
                        erased_descriptor(param, x->base.base.loc)});
                    desc_idx++;
                }
                copy->m_args = extended.p;
                copy->n_args = extended.size();
            }
        }
        return &copy->base.base;
    }

    // The component of the generic type instance designated by `v` that
    // corresponds to the component `member` of a generic definition the
    // instance's definition extends: that of the parent instance (TD-45).
    ASR::symbol_t *inherited_instance_component(ASR::expr_t *v, ASR::symbol_t *member) {
        member = ASRUtils::symbol_get_past_external(member);
        ASR::symbol_t *owner = ASRUtils::get_asr_owner(member);
        if (!owner || !ASR::is_a<ASR::Struct_t>(*owner) ||
                !ASRUtils::generic_type_definition_metadata(*ASR::down_cast<ASR::Struct_t>(owner)) ||
                !ASR::is_a<ASR::StructType_t>(*ASRUtils::extract_type(ASRUtils::expr_type(v)))) {
            return nullptr;
        }
        ASR::symbol_t *declared = ASRUtils::get_struct_sym_from_struct_expr(v);
        declared = declared ? ASRUtils::symbol_get_past_external(declared) : nullptr;
        std::set<ASR::symbol_t*> seen;
        for (ASR::symbol_t *type = declared;
                type && ASR::is_a<ASR::Struct_t>(*type) && seen.insert(type).second;
                type = ASR::down_cast<ASR::Struct_t>(type)->m_parent
                    ? ASRUtils::symbol_get_past_external(
                        ASR::down_cast<ASR::Struct_t>(type)->m_parent) : nullptr) {
            auto *structure = ASR::down_cast<ASR::Struct_t>(type);
            auto *instance = ASRUtils::generic_type_instance(*structure);
            if (instance && &ASRUtils::generic_instance_definition(*instance)->base == owner) {
                return type == declared
                    ? nullptr : structure->m_symtab->get_symbol(ASRUtils::symbol_name(member));
            }
        }
        return nullptr;
    }

    ASR::asr_t* duplicate_StructInstanceMember(ASR::StructInstanceMember_t *x) {
        ASR::expr_t *v = duplicate_expr(x->m_v);
        if (ASR::symbol_t *inherited = inherited_instance_component(v, x->m_m)) {
            return ASR::make_StructInstanceMember_t(al, x->base.base.loc, v,
                ASRUtils::import_struct_instance_member(al, inherited, new_scope),
                ASRUtils::duplicate_type(al, ASRUtils::symbol_type(inherited)),
                duplicate_expr(x->m_value));
        }
        ASR::ttype_t *t = substitute_type(&x->base, x->m_type);
        ASR::expr_t *value = duplicate_expr(x->m_value);

        std::string s_name = ASRUtils::symbol_name(x->m_m);
        SymbolInstantiator t_i(al, template_scope, new_scope, type_subs, symbol_subs, s_name, x->m_m);
        // old_scope is the procedure (or construct) that contains this
        // member reference. The member symbol itself may live in the module.
        t_i.source_scope = old_scope;
        ASR::symbol_t *s = t_i.instantiate();

        // An array member whose bounds depend on a deferred constant is a
        // FixedSizeArray in the instantiated struct (see
        // fix_substituted_array_physical_type), so its reference must have
        // the same type, not the PointerArray type it had in the template.
        ASR::symbol_t *member = ASRUtils::symbol_get_past_external(s);
        if (ASR::is_a<ASR::Variable_t>(*member) && ASR::is_a<ASR::Array_t>(*t)) {
            ASR::ttype_t *member_type = ASRUtils::symbol_type(member);
            if (ASR::is_a<ASR::Array_t>(*member_type)
                    && ASRUtils::extract_physical_type(member_type)
                        == ASR::array_physical_typeType::FixedSizeArray
                    && ASRUtils::extract_physical_type(t)
                        == ASR::array_physical_typeType::PointerArray) {
                t = ASRUtils::duplicate_type(al, member_type);
            }
        }
        // A procedure component has the type of its instantiated interface
        // (see SymbolInstantiator::instantiate_Variable), which substitute_type
        // does not derive from the template's procedure type.
        if (ASR::is_a<ASR::Variable_t>(*member) &&
                ASR::is_a<ASR::FunctionType_t>(*ASRUtils::type_get_past_pointer(t))) {
            t = ASRUtils::import_trait_type(al, ASRUtils::import_procedure_type(al,
                ASRUtils::symbol_type(member), new_scope), new_scope);
        }

        return ASR::make_StructInstanceMember_t(al, x->base.base.loc, v, s, t, value);
    }

    ASR::asr_t* duplicate_ListItem(ASR::ListItem_t *x) {
        ASR::expr_t *m_a = duplicate_expr(x->m_a);
        ASR::expr_t *m_pos = duplicate_expr(x->m_pos);
        ASR::ttype_t *type = substitute_type(&x->base, x->m_type);
        ASR::expr_t *m_value = duplicate_expr(x->m_value);

        return ASR::make_ListItem_t(al, x->base.base.loc,
            m_a, m_pos, type, m_value);
    }

    ASR::asr_t* duplicate_Cast(ASR::Cast_t *x) {
        ASR::expr_t *arg = duplicate_expr(x->m_arg);
        ASR::ttype_t *type = substitute_type(x->m_arg, ASRUtils::expr_type(x->m_arg));
        if (x->m_kind == ASR::cast_kindType::IntegerToReal && ASRUtils::is_real(*type)) {
            return (ASR::asr_t*) arg;
        }
        auto *cast = ASR::down_cast2<ASR::Cast_t>(ASRUtils::make_Cast_t_value(
            al, x->base.base.loc, arg, x->m_kind, duplicate_ttype(x->m_type)));
        cast->m_dest = duplicate_expr(x->m_dest);
        return &cast->base.base;
    }

    template <typename T>
    ASR::asr_t* make_constructor_dt_visible(ASR::asr_t* result) {
        auto *copy = ASR::down_cast2<T>(result);
        ASR::symbol_t *dt_sym = visible_evidence(copy->m_dt_sym);
        if (dt_sym != copy->m_dt_sym) {
            copy->m_dt_sym = dt_sym;
            if (copy->m_type && ASR::is_a<ASR::StructType_t>(*copy->m_type)) {
                copy->m_type = ASRUtils::make_StructType_t_util(al,
                    copy->base.base.loc, dt_sym,
                    ASR::down_cast<ASR::StructType_t>(copy->m_type)->m_is_cstruct);
            }
        }
        if (copy->m_type) {
            copy->m_type = ASRUtils::import_trait_type(al, copy->m_type, new_scope);
        }
        return result;
    }

    // A structure constructor of a type declared in a template procedure
    // constructs the instance of the type in the instantiated procedure.
    ASR::asr_t* duplicate_StructConstructor(ASR::StructConstructor_t* x) {
        ASR::asr_t* result = generic_instance_struct_constructor(x);
        ASR::symbol_t* local_type = instantiated_local_type(
            ASRUtils::symbol_get_past_external(x->m_dt_sym));
        result = construct_local_type<ASR::StructConstructor_t>(al, result, local_type);
        return make_constructor_dt_visible<ASR::StructConstructor_t>(result);
    }

    // The defined input/output procedures that a statement of the template
    // body resolved are imported into its scope; the instance names the
    // imports of its own scope.
    ASR::asr_t* duplicate_StringFormat(ASR::StringFormat_t* x) {
        ASR::StringFormat_t* copy = ASR::down_cast2<ASR::StringFormat_t>(
            BaseExprStmtDuplicator<BodyInstantiator>::duplicate_StringFormat(x));
        auto local = [&](ASR::symbol_t* symbol) -> ASR::symbol_t* {
            if (!symbol) return nullptr;
            ASR::symbol_t* scoped = new_scope->resolve_symbol(ASRUtils::symbol_name(symbol));
            return scoped ? scoped : symbol;
        };
        ASR::dtio_binding_t* bindings = al.allocate<ASR::dtio_binding_t>(x->n_dtio_bindings);
        for (size_t i = 0; i < x->n_dtio_bindings; i++) {
            bindings[i] = x->m_dtio_bindings[i];
            bindings[i].m_type_declaration = local(bindings[i].m_type_declaration);
            bindings[i].m_procedure = local(bindings[i].m_procedure);
            bindings[i].m_callback = local(bindings[i].m_callback);
        }
        copy->m_dtio_bindings = bindings;
        return &copy->base.base;
    }

    ASR::asr_t* duplicate_StructConstant(ASR::StructConstant_t* x) {
        ASR::asr_t* result = BaseExprStmtDuplicator<BodyInstantiator>
            ::duplicate_StructConstant(x);
        ASR::symbol_t* local_type = instantiated_local_type(
            ASRUtils::symbol_get_past_external(x->m_dt_sym));
        result = construct_local_type<ASR::StructConstant_t>(al, result, local_type);
        return make_constructor_dt_visible<ASR::StructConstant_t>(result);
    }

    /* stmt */

    ASR::asr_t* duplicate_IntrinsicElementalFunction(
            ASR::IntrinsicElementalFunction_t* x) {
        Vec<ASR::expr_t*> args;
        args.reserve(al, x->n_args);
        for (size_t i = 0; i < x->n_args; i++) {
            args.push_back(al, duplicate_expr(x->m_args[i]));
        }
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        if (ASR::asr_t* rebuilt = rebuild_concrete_intrinsic_elemental(al, x, args, type)) {
            return rebuilt;
        }
        ASR::expr_t* value = duplicate_expr(x->m_value);
        return ASRUtils::make_IntrinsicElementalFunction_t_util(al,
            x->base.base.loc, x->m_intrinsic_id, args.p, args.size(),
            x->m_overload_id, type, value);
    }

    ASR::asr_t* duplicate_IntrinsicArrayFunction(
            ASR::IntrinsicArrayFunction_t* x) {
        Vec<ASR::expr_t*> args;
        args.reserve(al, x->n_args);
        for (size_t i = 0; i < x->n_args; i++) {
            args.push_back(al, duplicate_expr(x->m_args[i]));
        }
        ASR::ttype_t* type = duplicate_ttype(x->m_type);
        ASR::expr_t* value = duplicate_expr(x->m_value);
        return ASRUtils::make_IntrinsicArrayFunction_t_util(al,
            x->base.base.loc, x->m_arr_intrinsic_id, args.p, args.size(),
            x->m_overload_id, type, value);
    }

    ASR::asr_t* duplicate_AssociateBlockCall(ASR::AssociateBlockCall_t* x) {
        ASR::symbol_t* m = new_scope->get_symbol(ASRUtils::symbol_name(x->m_m));
        LCOMPILERS_ASSERT(m != nullptr && ASR::is_a<ASR::AssociateBlock_t>(*m));
        return ASR::make_AssociateBlockCall_t(al, x->base.base.loc, m);
    }

    ASR::asr_t* duplicate_BlockCall(ASR::BlockCall_t* x) {
        ASR::symbol_t* m = new_scope->get_symbol(ASRUtils::symbol_name(x->m_m));
        LCOMPILERS_ASSERT(m != nullptr && ASR::is_a<ASR::Block_t>(*m));
        return ASR::make_BlockCall_t(al, x->base.base.loc, x->m_label, m);
    }

    ASR::asr_t* duplicate_Assignment(ASR::Assignment_t *x) {
        ASR::expr_t *target = duplicate_expr(x->m_target);
        ASR::expr_t *value = duplicate_expr(x->m_value);
        ASR::stmt_t *overloaded = duplicate_stmt(x->m_overloaded);
        ASR::ttype_t *target_type = target ? ASRUtils::expr_type(target) : nullptr;
        if (!overloaded && target_type &&
                ASR::is_a<ASR::TraitObjectType_t>(*ASRUtils::extract_type(target_type))) {
            return ASR::make_TraitAssignment_t(al, x->base.base.loc, target, value, nullptr);
        }
        return ASRUtils::make_Assignment_t_util(al, x->base.base.loc, target, value, overloaded, false, false);
    }

    /* array_index */

    ASR::array_index_t duplicate_array_index(ASR::array_index_t x) {
        ASR::expr_t *left = duplicate_expr(x.m_left);
        ASR::expr_t *right = duplicate_expr(x.m_right);
        ASR::expr_t *step = duplicate_expr(x.m_step);
        ASR::array_index_t result;
        result.loc = x.loc;
        result.m_left = left;
        result.m_right = right;
        result.m_step = step;
        return result;
    }

    /* utility */

    // The generated duplicator visits expression types recursively, including
    // array and allocatable wrappers, so substitute their deferred leaves.
    ASR::asr_t* duplicate_TypeParameter(ASR::TypeParameter_t* x) {
        return &substitute_type(nullptr, &x->base)->base;
    }

    // A bound or a character length of an expression's type may refer to a
    // named constant local to the instantiated procedure, e.g. `k` in
    // `integer, parameter :: k = n; integer :: x(k)`, which has a value once
    // the deferred constant `n` is substituted. Use that value, as the
    // frontend does for the same declaration outside a template, so that
    // the type does not depend on a symbol of the procedure's scope (passes
    // copy expression types into new functions, e.g. the helpers of array
    // intrinsics).
    ASR::expr_t* fold_dimension(ASR::expr_t* dim) {
        if (dim && ASRUtils::expr_value(dim)) {
            return ASRUtils::expr_value(dim);
        }
        return dim;
    }

    ASR::asr_t* duplicate_String(ASR::String_t* x) {
        ASR::String_t* s = ASR::down_cast<ASR::String_t>(ASR::ttype_mutable_copy(al,
            ASRUtils::TYPE(BaseExprStmtDuplicator::duplicate_String(x))));
        s->m_len = fold_dimension(s->m_len);
        return (ASR::asr_t*)ASR::intern_ttype_node(al, &s->base);
    }

    ASR::asr_t* duplicate_Array(ASR::Array_t* x) {
        // The bounds of the copy are folded below.
        ASR::Array_t* array = ASR::down_cast<ASR::Array_t>(ASR::ttype_mutable_copy(al,
            ASRUtils::TYPE(BaseExprStmtDuplicator::duplicate_Array(x))));
        for (size_t i = 0; i < array->n_dims; i++) {
            array->m_dims[i].m_start = fold_dimension(array->m_dims[i].m_start);
            array->m_dims[i].m_length = fold_dimension(array->m_dims[i].m_length);
        }
        // Substitution can change the layout: character arrays cannot be fixed-size.
        return &ASRUtils::make_Array_t_util(al, array->base.base.loc,
            array->m_type, array->m_dims, array->n_dims, ASR::abiType::Source,
            false, array->m_physical_type, true, false, true,
            array->m_memory_space)->base;
    }

    // The instance, declared in the instantiated procedure, of the type
    // `struct_sym` declared in a procedure of the template that encloses
    // old_scope, or nullptr for any other type.
    ASR::symbol_t* instantiated_local_type(ASR::symbol_t* struct_sym) {
        if (!SymbolInstantiator::is_procedure_local_type(struct_sym)) {
            return nullptr;
        }
        SymbolTable* struct_scope = ASRUtils::symbol_parent_symtab(struct_sym);
        SymbolTable* o = old_scope;
        SymbolTable* n = new_scope;
        while (o != nullptr && n != nullptr && o != struct_scope) {
            o = o->parent;
            n = n->parent;
        }
        if (o == nullptr || n == nullptr) {
            return nullptr;
        }
        return n->get_symbol(ASRUtils::symbol_name(struct_sym));
    }

    // TODO: join this with the other substitute_type
    ASR::ttype_t* substitute_type(ASR::expr_t* expr, ASR::ttype_t *ttype) {
        switch (ttype->type) {
            case (ASR::ttypeType::TypeParameter) : {
                ASR::TypeParameter_t *param = ASR::down_cast<ASR::TypeParameter_t>(ttype);
                if (type_subs.find(param->m_param) == type_subs.end()) {
                    // A parameter of a nested template, left deferred
                    return ASRUtils::duplicate_type(al, ttype);
                }
                // The trait contracts that the components of a derived type
                // argument name are referenced through imports of the
                // instance's scope, which a module file can resolve.
                ASR::ttype_t *result = ASRUtils::substitute_class_type_parameter(al, param,
                    ASRUtils::duplicate_type(al, type_subs[param->m_param].first),
                    type_subs[param->m_param].second);
                if (ASR::is_a<ASR::TraitObjectType_t>(*result)) {
                    result = substitute_trait_parameter_object(al, result, type_subs, new_scope);
                }
                return ASRUtils::import_trait_type(al, result, new_scope);
            }
            case (ASR::ttypeType::List) : {
                ASR::List_t *tlist = ASR::down_cast<ASR::List_t>(ttype);
                return ASRUtils::TYPE(ASR::make_List_t(al, ttype->base.loc,
                    substitute_type(expr, tlist->m_type)));
            }
            case (ASR::ttypeType::StructType) : {
                ASR::StructType_t *s = ASR::down_cast<ASR::StructType_t>(ttype);
                ASR::symbol_t* struct_sym = ASRUtils::symbol_get_past_external(
                    ASRUtils::get_struct_sym_from_struct_expr(expr));
                std::string struct_name = ASRUtils::symbol_name(struct_sym);
                ASR::symbol_t* local_type = instantiated_local_type(struct_sym);
                if (local_type != nullptr) {
                    ttype = ASRUtils::make_StructType_t_util(
                        al, s->base.base.loc, local_type, s->m_is_cstruct);
                } else if (symbol_subs.find(struct_name) != symbol_subs.end()) {
                    ASR::symbol_t *sym = symbol_subs[struct_name];
                    ttype = ASRUtils::make_StructType_t_util(
                        al, s->base.base.loc, sym, s->m_is_cstruct);
                }
                // The types of the components, such as class(IFactory), name
                // trait contracts through imports of the template's scopes.
                return ASRUtils::import_trait_type(al, ttype, new_scope);
            }
            case (ASR::ttypeType::String) : {
                return duplicate_ttype(ttype);
            }
            case (ASR::ttypeType::Array) : {
                ASR::Array_t *a = ASR::down_cast<ASR::Array_t>(ttype);
                ASR::ttype_t *t = substitute_type(expr, a->m_type);
                ASR::array_physical_typeType phys = a->m_physical_type;
                ASR::dimension_t* m_dims = nullptr;
                size_t n_dims = ASRUtils::extract_dimensions_from_ttype(ttype, m_dims);
                Vec<ASR::dimension_t> new_dims;
                new_dims.reserve(al, n_dims);
                for (size_t i = 0; i < n_dims; i++) {
                    ASR::dimension_t old_dim = m_dims[i];
                    ASR::dimension_t new_dim;
                    new_dim.loc = old_dim.loc;
                    new_dim.m_start = duplicate_expr(old_dim.m_start);
                    new_dim.m_length = duplicate_expr(old_dim.m_length);
                    new_dims.push_back(al, new_dim);
                }
                if (phys == ASR::array_physical_typeType::DescriptorArray) {
                    return ASRUtils::make_Array_t_util(al, t->base.loc,
                        t, new_dims.p, new_dims.size());
                }
                return ASRUtils::make_Array_t_util(al, t->base.loc,
                    t, new_dims.p, new_dims.size(), ASR::abiType::Source,
                    false, phys, true);
            }
            case (ASR::ttypeType::Allocatable): {
                ASR::Allocatable_t *a = ASR::down_cast<ASR::Allocatable_t>(ttype);
                return ASRUtils::TYPE(ASRUtils::make_Allocatable_t_util(al, ttype->base.loc,
                    substitute_type(expr, a->m_type)));
            }
            case (ASR::ttypeType::Pointer) : {
                ASR::Pointer_t *p = ASR::down_cast<ASR::Pointer_t>(ttype);
                return ASRUtils::make_Pointer_t_util(al, ttype->base.loc,
                    substitute_type(expr, p->m_type));
            }
            case (ASR::ttypeType::FunctionType) : {
                return duplicate_ttype(ttype);
            }
            // A trait contract the template named may be imported into a
            // scope the instantiation cannot see, e.g. a component's.
            case (ASR::ttypeType::TraitObjectType) :
            case (ASR::ttypeType::TraitOwnerList) : {
                return ASRUtils::import_trait_type(al, substitute_trait_parameter_object(
                    al, ttype, type_subs, new_scope), new_scope);
            }
            default : return ttype;
        }
    }
};

ASR::symbol_t* instantiate_symbol(Allocator &al,
        SymbolTable *target_scope,
        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs,
        std::map<std::string,ASR::symbol_t*>& symbol_subs,
        std::string new_sym_name, ASR::symbol_t *sym,
        diag::Diagnostics &diagnostics) {
    SymbolTable* template_scope = ASRUtils::symbol_parent_symtab(sym);
    SymbolInstantiator t(al, template_scope, target_scope, type_subs, symbol_subs, new_sym_name, sym,
        &diagnostics);
    t.instantiates_own_scope = true;
    return t.instantiate();
}

void instantiate_body(Allocator &al,
        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs,
        std::map<std::string,ASR::symbol_t*>& symbol_subs,
        ASR::symbol_t *new_sym, ASR::symbol_t *sym,
        std::set<ASR::symbol_t*>& instantiated_bodies) {
    SymbolTable* template_scope = ASRUtils::symbol_parent_symtab(sym);
    BodyInstantiator t(al, template_scope, type_subs, symbol_subs, new_sym, sym, instantiated_bodies);
    t.instantiate();
}

ASR::symbol_t* rename_symbol(Allocator &al,
        std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> &type_subs,
        SymbolTable *current_scope,
        std::string new_sym_name, ASR::symbol_t *sym) {
    SymbolRenamer t(al, type_subs, current_scope, new_sym_name);
    return t.rename_symbol(sym);
}

bool check_restriction(std::map<std::string, std::pair<ASR::ttype_t*, ASR::symbol_t*>> type_subs,
        std::map<std::string, ASR::symbol_t*> &symbol_subs,
        ASR::Function_t *f, ASR::symbol_t *sym_arg, const Location &loc,
        diag::Diagnostics &diagnostics,
        const std::function<void ()> semantic_abort, bool report=true) {
    std::string f_name = f->m_name;
    ASR::Function_t *arg = ASR::down_cast<ASR::Function_t>(ASRUtils::symbol_get_past_external(sym_arg));
    std::string arg_name = arg->m_name;
    if (f->n_args != arg->n_args) {
        if (report) {
            std::string f_narg = std::to_string(f->n_args);
            std::string arg_narg = std::to_string(arg->n_args);
            diagnostics.add(diag::Diagnostic(
                "Number of arguments mismatch, restriction expects a function with " + f_narg
                    + " parameters, but a function with " + arg_narg + " parameters is provided",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label(arg_name + " has " + arg_narg + " parameters",
                                {loc, arg->base.base.loc}),
                        diag::Label(f_name + " has " + f_narg + " parameters",
                                {f->base.base.loc})
                    }
            ));
            semantic_abort();
        }
        return false;
    }
    for (size_t i = 0; i < f->n_args; i++) {
        ASR::ttype_t *f_param = ASRUtils::expr_type(f->m_args[i]);
        ASR::ttype_t *arg_param = ASRUtils::expr_type(arg->m_args[i]);
        if (!ASRUtils::types_equal_with_substitution(f_param, arg_param, type_subs, f->m_args[i], arg->m_args[i])) {
            if (report) {
                std::string rtype = ASRUtils::type_to_str_with_substitution(f->m_args[i], f_param, type_subs);
                std::string rvar = ASRUtils::symbol_name(
                                    ASR::down_cast<ASR::Var_t>(f->m_args[i])->m_v);
                std::string atype = ASRUtils::type_to_str_fortran_expr(arg_param, arg->m_args[i]);
                std::string avar = ASRUtils::symbol_name(
                                    ASR::down_cast<ASR::Var_t>(arg->m_args[i])->m_v);
                diagnostics.add(diag::Diagnostic(
                    "Restriction type mismatch with provided function argument",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {loc}),
                        diag::Label("Restriction's parameter " + rvar + " of type " + rtype,
                                {f->m_args[i]->base.loc}),
                        diag::Label("Function's parameter " + avar + " of type " + atype,
                                {arg->m_args[i]->base.loc})
                    }
                ));
                semantic_abort();
            }
            return false;
        }
    }
    if (f->m_return_var) {
        if (!arg->m_return_var) {
            if (report) {
                std::string msg = "The restriction argument " + arg_name
                    + " should have a return value";
                diagnostics.add(diag::Diagnostic(msg,
                    diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
                semantic_abort();
            }
            return false;
        }
        ASR::ttype_t *f_ret = ASRUtils::expr_type(f->m_return_var);
        ASR::ttype_t *arg_ret = ASRUtils::expr_type(arg->m_return_var);
        if (!ASRUtils::types_equal_with_substitution(f_ret, arg_ret, type_subs, f->m_return_var, arg->m_return_var)) {
            if (report) {
                std::string rtype = ASRUtils::type_to_str_with_substitution(f->m_return_var, f_ret, type_subs);
                std::string atype = ASRUtils::type_to_str_fortran_expr(arg_ret, arg->m_return_var);
                diagnostics.add(diag::Diagnostic(
                    "Restriction type mismatch with provided function argument",
                    diag::Level::Error, diag::Stage::Semantic, {
                        diag::Label("", {loc}),
                        diag::Label("Requirement's return type " + rtype,
                            {f->m_return_var->base.loc}),
                        diag::Label("Function's return type " + atype,
                            {arg->m_return_var->base.loc})
                    }
                ));
                semantic_abort();
            }
            return false;
        }
    } else {
        if (arg->m_return_var) {
            if (report) {
                std::string msg = "The restriction argument " + arg_name
                    + " should not have a return value";
                diagnostics.add(diag::Diagnostic(msg,
                    diag::Level::Error, diag::Stage::Semantic, {diag::Label("", {loc})}));
                semantic_abort();
            }
            return false;
        }
    }
    symbol_subs[f_name] = sym_arg;
    return true;
}

} // namespace LFortran

} // namespace LCompilers
