#include <map>
#include <string>

#include <libasr/asr.h>
#include <libasr/asr_utils.h>
#include <libasr/asr_verify.h>
#include <libasr/pass/existential_string_array.h>
#include <libasr/pass/pass_utils.h>

namespace LCompilers {

using ASR::down_cast;
using ASR::is_a;

namespace {

struct BoxStructInfo {
    ASR::symbol_t *struct_sym = nullptr;
    ASR::symbol_t *value_member = nullptr;
    ASR::ttype_t *struct_type = nullptr;
    ASR::ttype_t *value_type = nullptr;
};

class ExistentialStringDetector : public ASR::BaseWalkVisitor<ExistentialStringDetector> {
public:
    bool found = false;

    void visit_String(const ASR::String_t &x) {
        if (x.m_len_kind == ASR::string_length_kindType::ExistentialLength) {
            found = true;
        }
    }
};

class ExistentialStringArrayLowering {
public:
    Allocator &al;
    ASR::TranslationUnit_t &unit;
    std::map<int, BoxStructInfo> boxes;

    ExistentialStringArrayLowering(Allocator &al_, ASR::TranslationUnit_t &unit_)
        : al(al_), unit(unit_) {}

    BoxStructInfo &get_or_create_box(int kind, const Location &loc) {
        auto it = boxes.find(kind);
        if (it != boxes.end()) return it->second;

        SymbolTable *root = unit.m_symtab;
        std::string base_name = "__existential_string_k" + std::to_string(kind);
        std::string struct_name = root->get_symbol(base_name)
            ? root->get_unique_name(base_name, false)
            : base_name;

        SymbolTable *members_scope = al.make_new<SymbolTable>(root);
        ASR::ttype_t *deferred_str = ASRUtils::TYPE(ASR::make_String_t(al, loc,
            kind, nullptr,
            ASR::string_length_kindType::DeferredLength,
            ASR::string_physical_typeType::DescriptorString));
        ASR::ttype_t *value_type = ASRUtils::TYPE(ASR::make_Allocatable_t(al, loc,
            deferred_str));
        ASR::symbol_t *value_sym = ASR::down_cast<ASR::symbol_t>(
            ASRUtils::make_Variable_t_util(al, loc, members_scope, s2c(al, "value"),
                nullptr, 0, ASR::intentType::Local, nullptr, nullptr,
                ASR::storage_typeType::Default, value_type, nullptr,
                ASR::abiType::Source, ASR::accessType::Public,
                ASR::presenceType::Required, false));
        members_scope->add_symbol("value", value_sym);

        Vec<char*> member_names;
        member_names.reserve(al, 1);
        member_names.push_back(al, s2c(al, "value"));

        ASR::symbol_t *struct_sym = ASR::down_cast<ASR::symbol_t>(ASR::make_Struct_t(
            al, loc, members_scope, s2c(al, struct_name), nullptr,
            nullptr, 0, member_names.p, member_names.size(), nullptr, 0,
            ASR::abiType::Source, ASR::accessType::Public, false, false, false,
            nullptr, 0, nullptr, nullptr, nullptr, 0, nullptr, false,
            nullptr, 0, nullptr, nullptr));
        ASR::ttype_t *struct_type = ASRUtils::make_StructType_t_util(al, loc,
            struct_sym, true);
        ASR::down_cast<ASR::Struct_t>(struct_sym)->m_struct_signature = struct_type;
        members_scope->asr_owner = (ASR::asr_t*)struct_sym;
        root->add_symbol(struct_name, struct_sym);

        BoxStructInfo info;
        info.struct_sym = struct_sym;
        info.value_member = value_sym;
        info.struct_type = struct_type;
        info.value_type = value_type;
        return boxes.emplace(kind, info).first->second;
    }

    ASR::ttype_t *rewrite_type(ASR::ttype_t *t, ASR::symbol_t **out_decl = nullptr) {
        if (!t) return t;
        switch (t->type) {
            case ASR::ttypeType::Allocatable: {
                auto *a = down_cast<ASR::Allocatable_t>(t);
                ASR::ttype_t *inner = rewrite_type(a->m_type, out_decl);
                if (inner == a->m_type) return t;
                return ASRUtils::TYPE(ASR::make_Allocatable_t(al, t->base.loc, inner));
            }
            case ASR::ttypeType::Pointer: {
                auto *p = down_cast<ASR::Pointer_t>(t);
                ASR::ttype_t *inner = rewrite_type(p->m_type, out_decl);
                if (inner == p->m_type) return t;
                return ASRUtils::TYPE(ASR::make_Pointer_t(al, t->base.loc, inner));
            }
            case ASR::ttypeType::Array: {
                auto *arr = down_cast<ASR::Array_t>(t);
                if (ASRUtils::is_existential_string(arr->m_type)) {
                    auto *str = down_cast<ASR::String_t>(
                        ASRUtils::type_get_past_allocatable(arr->m_type));
                    BoxStructInfo &box = get_or_create_box(str->m_kind, t->base.loc);
                    if (out_decl) *out_decl = box.struct_sym;
                    ASR::array_physical_typeType phys =
                        arr->m_physical_type == ASR::array_physical_typeType::AssumedRankArray
                            ? ASR::array_physical_typeType::AssumedRankArray
                            : ASR::array_physical_typeType::DescriptorArray;
                    return ASRUtils::TYPE(ASR::make_Array_t(al, t->base.loc,
                        box.struct_type, arr->m_dims, arr->n_dims, phys,
                        arr->m_memory_space));
                }
                ASR::ttype_t *new_elem = rewrite_type(arr->m_type);
                if (new_elem == arr->m_type) return t;
                return ASRUtils::TYPE(ASR::make_Array_t(al, t->base.loc,
                    new_elem, arr->m_dims, arr->n_dims, arr->m_physical_type,
                    arr->m_memory_space));
            }
            case ASR::ttypeType::StructType: {
                auto *st = down_cast<ASR::StructType_t>(t);
                bool changed = false;
                Vec<ASR::ttype_t*> member_types;
                member_types.reserve(al, st->n_data_member_types);
                for (size_t i = 0; i < st->n_data_member_types; i++) {
                    ASR::ttype_t *nt = rewrite_type(st->m_data_member_types[i]);
                    if (nt != st->m_data_member_types[i]) changed = true;
                    member_types.push_back(al, nt);
                }
                Vec<ASR::ttype_t*> fn_types;
                fn_types.reserve(al, st->n_member_function_types);
                for (size_t i = 0; i < st->n_member_function_types; i++) {
                    ASR::ttype_t *nt = rewrite_type(st->m_member_function_types[i]);
                    if (nt != st->m_member_function_types[i]) changed = true;
                    fn_types.push_back(al, nt);
                }
                if (!changed) return t;
                return ASRUtils::TYPE(ASR::make_StructType_t(
                    al, st->base.base.loc,
                    member_types.p, member_types.size(),
                    fn_types.p, fn_types.size(),
                    st->m_is_cstruct, st->m_is_unlimited_polymorphic));
            }
            case ASR::ttypeType::FunctionType: {
                auto *ft = down_cast<ASR::FunctionType_t>(t);
                bool changed = false;
                Vec<ASR::ttype_t*> arg_types;
                arg_types.reserve(al, ft->n_arg_types);
                for (size_t i = 0; i < ft->n_arg_types; i++) {
                    ASR::ttype_t *nt = rewrite_type(ft->m_arg_types[i]);
                    if (nt != ft->m_arg_types[i]) changed = true;
                    arg_types.push_back(al, nt);
                }
                ASR::ttype_t *ret_t = rewrite_type(ft->m_return_var_type);
                if (ret_t != ft->m_return_var_type) changed = true;
                if (!changed) return t;
                return ASRUtils::TYPE(ASR::make_FunctionType_t(al, t->base.loc,
                    arg_types.p, arg_types.size(), ret_t, ft->m_abi, ft->m_deftype,
                    ft->m_bindc_name, ft->m_elemental, ft->m_pure, ft->m_module,
                    ft->m_inline, ft->m_static, ft->m_restrictions, ft->n_restrictions,
                    ft->m_is_restriction, ft->m_exec_space));
            }
            default:
                return t;
        }
    }

    void rewrite_symtab(SymbolTable *symtab) {
        if (!symtab) return;
        // Snapshot keys because creating box structs adds to root symtab.
        std::vector<ASR::symbol_t*> symbols;
        symbols.reserve(symtab->get_scope().size());
        for (auto &kv : symtab->get_scope()) {
            symbols.push_back(kv.second);
        }
        for (ASR::symbol_t *sym : symbols) {
            switch (sym->type) {
                case ASR::symbolType::Variable: {
                    auto *v = down_cast<ASR::Variable_t>(sym);
                    ASR::symbol_t *decl = nullptr;
                    ASR::ttype_t *nt = rewrite_type(v->m_type, &decl);
                    if (nt != v->m_type) {
                        v->m_type = nt;
                        if (decl) v->m_type_declaration = decl;
                    }
                    break;
                }
                case ASR::symbolType::Function: {
                    auto *f = down_cast<ASR::Function_t>(sym);
                    rewrite_symtab(f->m_symtab);
                    f->m_function_signature = rewrite_type(f->m_function_signature);
                    break;
                }
                case ASR::symbolType::Struct: {
                    auto *s = down_cast<ASR::Struct_t>(sym);
                    rewrite_symtab(s->m_symtab);
                    s->m_struct_signature = rewrite_type(s->m_struct_signature);
                    break;
                }
                case ASR::symbolType::Module: {
                    rewrite_symtab(down_cast<ASR::Module_t>(sym)->m_symtab);
                    break;
                }
                case ASR::symbolType::Program: {
                    rewrite_symtab(down_cast<ASR::Program_t>(sym)->m_symtab);
                    break;
                }
                case ASR::symbolType::Block: {
                    rewrite_symtab(down_cast<ASR::Block_t>(sym)->m_symtab);
                    break;
                }
                case ASR::symbolType::AssociateBlock: {
                    rewrite_symtab(down_cast<ASR::AssociateBlock_t>(sym)->m_symtab);
                    break;
                }
                default:
                    break;
            }
        }
    }

    int box_array_kind(ASR::ttype_t *t) const {
        if (!t) return -1;
        t = ASRUtils::type_get_past_allocatable(ASRUtils::type_get_past_pointer(t));
        if (!t || !is_a<ASR::Array_t>(*t)) return -1;
        ASR::ttype_t *elem = down_cast<ASR::Array_t>(t)->m_type;
        for (const auto &kv : boxes) {
            if (elem == kv.second.struct_type) return kv.first;
        }
        return -1;
    }

    ASR::expr_t *wrap_in_box(ASR::expr_t *str_expr, BoxStructInfo &box) {
        const Location &loc = str_expr->base.loc;
        Vec<ASR::call_arg_t> args;
        args.reserve(al, 1);
        args.push_back(al, ASR::call_arg_t{loc, str_expr});
        return ASRUtils::EXPR(ASR::make_StructConstructor_t(al, loc,
            box.struct_sym, args.p, args.size(), box.struct_type, nullptr));
    }
};

class ExistentialStringExprReplacer : public ASR::BaseExprReplacer<ExistentialStringExprReplacer> {
public:
    ExistentialStringArrayLowering &lowering;

    ExistentialStringExprReplacer(ExistentialStringArrayLowering &lowering_)
        : lowering(lowering_) {}

    void replace_ArrayItem(ASR::ArrayItem_t *x) {
        ASR::expr_t **slot = current_expr;
        bool is_existential = ASRUtils::is_existential_string(x->m_type);
        int char_kind = 1;
        if (is_existential) {
            char_kind = down_cast<ASR::String_t>(
                ASRUtils::type_get_past_allocatable(x->m_type))->m_kind;
        }
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_ArrayItem(x);
        if (!is_existential) return;
        BoxStructInfo &box = lowering.get_or_create_box(char_kind, x->base.base.loc);
        x->m_type = box.struct_type;
        *slot = ASRUtils::EXPR(ASR::make_StructInstanceMember_t(
            lowering.al, x->base.base.loc, ASRUtils::EXPR((ASR::asr_t*)x),
            box.value_member, box.value_type, nullptr));
    }

    void replace_ArrayConstructor(ASR::ArrayConstructor_t *x) {
        bool is_existential = ASRUtils::is_existential_string_array(x->m_type);
        int char_kind = 1;
        if (is_existential) {
            auto *arr = down_cast<ASR::Array_t>(
                ASRUtils::type_get_past_allocatable(x->m_type));
            char_kind = down_cast<ASR::String_t>(
                ASRUtils::type_get_past_allocatable(arr->m_type))->m_kind;
        }
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_ArrayConstructor(x);
        if (!is_existential) return;
        BoxStructInfo &box = lowering.get_or_create_box(char_kind, x->base.base.loc);
        for (size_t i = 0; i < x->n_args; i++) {
            ASR::expr_t *arg = x->m_args[i];
            if (is_a<ASR::ImpliedDoLoop_t>(*arg)) {
                auto *idl = down_cast<ASR::ImpliedDoLoop_t>(arg);
                for (size_t j = 0; j < idl->n_values; j++) {
                    if (!ASRUtils::is_array(ASRUtils::expr_type(idl->m_values[j]))) {
                        idl->m_values[j] = lowering.wrap_in_box(idl->m_values[j], box);
                    }
                }
                idl->m_type = lowering.rewrite_type(idl->m_type);
            } else if (!ASRUtils::is_array(ASRUtils::expr_type(arg))) {
                x->m_args[i] = lowering.wrap_in_box(arg, box);
            }
        }
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_ArraySection(ASR::ArraySection_t *x) {
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_ArraySection(x);
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_ArrayPhysicalCast(ASR::ArrayPhysicalCast_t *x) {
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_ArrayPhysicalCast(x);
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_FunctionCall(ASR::FunctionCall_t *x) {
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_FunctionCall(x);
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_StructInstanceMember(ASR::StructInstanceMember_t *x) {
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_StructInstanceMember(x);
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_ArrayBroadcast(ASR::ArrayBroadcast_t *x) {
        bool is_existential = ASRUtils::is_existential_string_array(x->m_type);
        int char_kind = 1;
        if (is_existential) {
            auto *arr = down_cast<ASR::Array_t>(
                ASRUtils::type_get_past_allocatable(x->m_type));
            char_kind = down_cast<ASR::String_t>(
                ASRUtils::type_get_past_allocatable(arr->m_type))->m_kind;
        }
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_ArrayBroadcast(x);
        if (is_existential) {
            BoxStructInfo &box = lowering.get_or_create_box(char_kind, x->base.base.loc);
            if (!ASRUtils::is_array(ASRUtils::expr_type(x->m_array))) {
                x->m_array = lowering.wrap_in_box(x->m_array, box);
            }
        }
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_StructConstructor(ASR::StructConstructor_t *x) {
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_StructConstructor(x);
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_ArrayReshape(ASR::ArrayReshape_t *x) {
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_ArrayReshape(x);
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_IfExp(ASR::IfExp_t *x) {
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_IfExp(x);
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_IntrinsicArrayFunction(ASR::IntrinsicArrayFunction_t *x) {
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_IntrinsicArrayFunction(x);
        x->m_type = lowering.rewrite_type(x->m_type);
    }

    void replace_ArrayConstant(ASR::ArrayConstant_t *x) {
        ASR::BaseExprReplacer<ExistentialStringExprReplacer>::replace_ArrayConstant(x);
        x->m_type = lowering.rewrite_type(x->m_type);
    }
};

class ExistentialStringStmtVisitor
    : public ASR::CallReplacerOnExpressionsVisitor<ExistentialStringStmtVisitor> {
public:
    ExistentialStringExprReplacer replacer;

    ExistentialStringStmtVisitor(ExistentialStringArrayLowering &lowering_)
        : replacer(lowering_) {}

    void call_replacer() {
        replacer.current_expr = current_expr;
        replacer.replace_expr(*current_expr);
    }

    void visit_Assignment(const ASR::Assignment_t &x) {
        ASR::CallReplacerOnExpressionsVisitor<ExistentialStringStmtVisitor>::visit_Assignment(x);
        int kind = replacer.lowering.box_array_kind(ASRUtils::expr_type(x.m_target));
        if (kind < 0) return;
        ASR::expr_t *val = x.m_value;
        ASR::ArrayPhysicalCast_t *cast = nullptr;
        if (is_a<ASR::ArrayPhysicalCast_t>(*val)) {
            cast = down_cast<ASR::ArrayPhysicalCast_t>(val);
            val = cast->m_arg;
        }
        if (is_a<ASR::ArrayBroadcast_t>(*val)) {
            auto *bcast = down_cast<ASR::ArrayBroadcast_t>(val);
            ASR::ttype_t *scalar_t = ASRUtils::expr_type(bcast->m_array);
            if (ASRUtils::is_character(*scalar_t) && !ASRUtils::is_array(scalar_t)) {
                BoxStructInfo &box = replacer.lowering.get_or_create_box(kind, val->base.loc);
                bcast->m_array = replacer.lowering.wrap_in_box(bcast->m_array, box);
                auto *old_arr = down_cast<ASR::Array_t>(
                    ASRUtils::type_get_past_allocatable(bcast->m_type));
                ASR::ttype_t *new_arr_t = ASRUtils::TYPE(ASR::make_Array_t(
                    replacer.lowering.al, bcast->m_type->base.loc,
                    box.struct_type, old_arr->m_dims, old_arr->n_dims,
                    ASR::array_physical_typeType::DescriptorArray,
                    old_arr->m_memory_space));
                bcast->m_type = new_arr_t;
                if (cast) {
                    cast->m_old = ASR::array_physical_typeType::DescriptorArray;
                    cast->m_new = ASR::array_physical_typeType::DescriptorArray;
                    cast->m_type = new_arr_t;
                }
            }
        }
    }
};

} // namespace

void pass_existential_string_array(Allocator &al, ASR::TranslationUnit_t &unit,
                                   const PassOptions &/*pass_options*/) {
    ExistentialStringDetector detector;
    detector.visit_TranslationUnit(unit);
    if (!detector.found) return;

    ExistentialStringArrayLowering lowering(al, unit);
    lowering.rewrite_symtab(unit.m_symtab);

    ExistentialStringStmtVisitor visitor(lowering);
    visitor.visit_TranslationUnit(unit);
}

} // namespace LCompilers
