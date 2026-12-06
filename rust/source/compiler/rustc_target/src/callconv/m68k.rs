use std::hash::Hash;

use rustc_abi::{
    BackendRepr, CanonAbi, FieldsShape, Float, Primitive, Reg, Size, TyAbiInterface, TyAndLayout,
};
use rustc_data_structures::fx::FxHashMap;

use crate::callconv::{ArgAbi, FnAbi};
use crate::spec::{Env, HasTargetSpec, Os};

// A GCC record's size alone does not determine its mode. For example,
// { char a[3]; char b; } is four bytes but has a block-mode member.
fn gnu_record_reg<'a, Ty, C>(
    cx: &C,
    layout: TyAndLayout<'a, Ty>,
    unions: &mut FxHashMap<Ty, Option<Reg>>,
) -> Option<Reg>
where
    Ty: TyAbiInterface<'a, C> + Copy + Eq + Hash,
{
    let layout = layout.peel_transparent_wrappers_from_non_1zst(cx);
    if layout.is_enum()
        || layout.is_complex_number(cx)
        || matches!(
            layout.backend_repr,
            BackendRepr::SimdVector { .. } | BackendRepr::SimdScalableVector { .. }
        )
    {
        return None;
    }
    let integer = match layout.size.bytes() {
        1 => Reg::i8(),
        2 => Reg::i16(),
        4 => Reg::i32(),
        8 => Reg::i64(),
        _ => return None,
    };

    match layout.fields {
        FieldsShape::Primitive => match layout.backend_repr {
            BackendRepr::Scalar(s) => match s.primitive() {
                Primitive::Float(Float::F32) => Some(Reg::f32()),
                Primitive::Float(Float::F64) => Some(Reg::f64()),
                Primitive::Pointer(_) | Primitive::Int(..) => Some(integer),
                _ => None,
            },
            _ => None,
        },
        FieldsShape::Array { count, .. } if count != 0 => {
            let element = gnu_record_reg(cx, layout.field(cx, 0), unions)?;
            Some(if count == 1 && element.size == layout.size { element } else { integer })
        }
        FieldsShape::Union(_) if layout.is_repr_c() => {
            // Do not expand repeated overlapping union types exponentially.
            if let Some(&reg) = unions.get(&layout.ty) {
                return reg;
            }
            let reg = (0..layout.fields.count())
                .all(|i| {
                    let field = layout.field(cx, i);
                    field.is_zst() || gnu_record_reg(cx, field, unions).is_some()
                })
                .then_some(integer);
            unions.insert(layout.ty, reg);
            reg
        }
        FieldsShape::Arbitrary { .. } if layout.is_repr_c() && layout.is_adt() => {
            let mut result = integer;
            for i in 0..layout.fields.count() {
                let field = layout.field(cx, i);
                if field.is_zst() {
                    continue;
                }
                let reg = gnu_record_reg(cx, field, unions)?;
                if layout.fields.offset(i) == Size::ZERO && field.size == layout.size {
                    // Only a field occupying the entire record can carry a float
                    // mode through it. Packed need not mean memory or integer.
                    result = reg;
                }
            }
            Some(result)
        }
        _ => None,
    }
}

fn classify_ret<Ty>(ret: &mut ArgAbi<'_, Ty>) {
    if ret.layout.is_aggregate() {
        ret.make_indirect();
    } else {
        ret.extend_integer_width_to(32);
    }
}

fn classify_arg<'a, Ty, C>(cx: &C, arg: &mut ArgAbi<'a, Ty>)
where
    Ty: TyAbiInterface<'a, C> + Copy,
{
    if !arg.layout.is_sized() {
        // Not touching this...
        return;
    }
    if arg.layout.pass_indirectly_in_non_rustic_abis(cx) {
        arg.make_indirect();
        return;
    }
    if arg.layout.is_aggregate() {
        arg.pass_by_stack_offset(None);
    } else {
        arg.extend_integer_width_to(32);
    }
}

pub(crate) fn compute_abi_info<'a, Ty, C>(cx: &C, fn_abi: &mut FnAbi<'a, Ty>)
where
    Ty: TyAbiInterface<'a, C> + Copy + Eq + Hash,
    C: HasTargetSpec,
{
    let spec = cx.target_spec();
    let ret = &mut fn_abi.ret;
    if fn_abi.conv == CanonAbi::C
        && spec.os == Os::Linux
        && spec.env == Env::Gnu
        && spec.llvm_target == "m68k-unknown-linux-gnu"
        && ret.layout.is_repr_c()
        && ret.layout.is_sized()
        && !ret.layout.is_uninhabited()
        && {
            let base = ret.layout.peel_transparent_wrappers_from_non_1zst(cx);
            base.is_adt() && !base.is_enum() && base.is_repr_c() && base.is_aggregate()
        }
    {
        if ret.is_ignore() {
            // GNU empty record, not Rust unit / C void.
            ret.make_indirect_from_ignore();
        } else if ret.layout.pass_indirectly_in_non_rustic_abis(cx) {
            ret.make_indirect();
        } else if let Some(reg) = gnu_record_reg(cx, ret.layout, &mut FxHashMap::default()) {
            // A float-mode record has the scalar float ABI. Keep float/double
            // in IR: explicit Soft/Hard and legacy Default are backend choices.
            ret.cast_to(reg);
        } else {
            // LLVM must place this sret pointer in A1 on GNU/Linux.
            ret.make_indirect();
        }
    } else if !ret.is_ignore() {
        classify_ret(ret);
    }

    for arg in fn_abi.args.iter_mut() {
        if arg.is_ignore() {
            continue;
        }
        classify_arg(cx, arg);
    }
}
