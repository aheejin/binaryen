/*
 * Copyright 2020 WebAssembly Community Group participants
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

//
// match.h - Provides a succinct, composable API for matching expression
// patterns and extracting their components.
//

#ifndef wasm_ir_match_h
#define wasm_ir_match_h

#include <concepts>
#include <cstddef>

#include "ir/abstract.h"
#include "wasm.h"

namespace wasm::Match {

// The available matchers are:
//
//  i32, i64, f32, f64
//
//    Match constants of the corresponding type. Takes zero or one argument. The
//    argument can be a specific value to match or it can be a pointer to a
//    value, Literal, or Const* at which to store the matched entity. Also
//    supports taking both a Literal* or Const** binder and a specific value.
//
//  bval, ival, fval
//
//    Match any boolean, any integer or any floating point constant. Takes
//    neither, either, or both of two possible arguments: first, a pointer to a
//    value, Literal, or Const* at which to store the matched entity and second,
//    a specific value to match.
//
//  constant
//
//    Matches any Const expression (or any numeric Const expression when given a
//    specific value). Takes neither, either, or both of two possible arguments:
//    first, a pointer to either Literal or Const* at which to store the matched
//    entity and second, a specific value (given as an int32_t) to match.
//
//  any
//
//    Matches any Expression. Optionally takes as an argument a pointer to
//    Expression* at which to store the matched Expression*.
//
//  unary
//
//    Matches Unary expressions. Takes an optional pointer to Unary* at which to
//    store the matched Unary*, followed by either a UnaryOp, an Abstract::Op,
//    or a UnaryOp* binder, followed by a matcher to apply to the unary
//    expression's operand.
//
//  binary
//
//    Matches Binary expressions. Takes an optional pointer to Binary* at which
//    to store the matched Binary*, followed by either a BinaryOp, an
//    Abstract::Op, or a BinaryOp* binder, followed by matchers to apply to the
//    binary expression's left and right operands.
//
//  select
//
//    Matches Select expressions. Takes an optional pointer to Select* at which
//    to store the matched Select*, followed by matchers to apply to the ifTrue,
//    ifFalse, and condition operands.
//
//  local
//
//    Matches LocalGet expressions. Takes an optional pointer to Index or
//    LocalGet* at which to store the matched local index or LocalGet*.
//
//  if_
//
//    Matches If expressions. Takes an optional pointer to If* at which to store
//    the matched If*, followed by matchers to apply to the condition and ifTrue
//    operands (matching an If without an else arm), or condition, ifTrue, and
//    ifFalse operands (matching an If with an else arm).
//
//  refIsNull
//
//    Matches RefIsNull expressions. Takes an optional pointer to RefIsNull* at
//    which to store the matched RefIsNull*, followed by a matcher to apply to
//    the value operand.
//
//  refTest
//
//    Matches RefTest expressions. Takes an optional pointer to RefTest* at
//    which to store the matched RefTest*, an optional Type or pointer to Type
//    describing or binding the castType, and a matcher to apply to the ref
//    operand.
//
//
// How to create custom matchers:
//
//  Any callable taking an `Expression*` and returning `bool` (satisfying the
//  `Matcher` concept) can be used directly and composed with built-in matchers:
//
//    auto prefixCall(Call** binder, Name prefix) {
//      return [=](Expression* expr) {
//        auto* call = expr->dynCast<Call>();
//        if (!call || !call->target.startsWith(prefix)) {
//          return false;
//        }
//        if (binder) {
//          *binder = call;
//        }
//        return true;
//      };
//    }
//
//    Call* call;
//    if (matches(expr, prefixCall(&call, "__foo"))) {
//      // `call` set to `expr` here
//    }

template<typename M>
concept Matcher = std::predicate<const M&, Expression*>;

// The main entrypoint for matching. If the match succeeds, all variables bound
// in the matcher will be set to their corresponding matched values. Otherwise,
// the value of the bound variables is unspecified and may have changed.
inline bool matches(Expression* expr, const Matcher auto& matcher) {
  return matcher(expr);
}

namespace Internal {

template<typename T> inline void bind(T* binder, const T& val) {
  if (binder) {
    *binder = val;
  }
}

struct BoolTrait {
  using Val = bool;
  static bool matchType(Literal lit) {
    return lit.type == Type::i32 && (uint32_t)lit.geti32() <= 1U;
  }
  static bool getVal(Literal lit) { return lit.geti32() != 0; }
};

struct I32Trait {
  using Val = int32_t;
  static bool matchType(Literal lit) { return lit.type == Type::i32; }
  static int32_t getVal(Literal lit) { return lit.geti32(); }
};

struct I64Trait {
  using Val = int64_t;
  static bool matchType(Literal lit) { return lit.type == Type::i64; }
  static int64_t getVal(Literal lit) { return lit.geti64(); }
};

struct IntTrait {
  using Val = int64_t;
  static bool matchType(Literal lit) { return lit.type.isInteger(); }
  static int64_t getVal(Literal lit) { return lit.getInteger(); }
};

struct F32Trait {
  using Val = float;
  static bool matchType(Literal lit) { return lit.type == Type::f32; }
  static float getVal(Literal lit) { return lit.getf32(); }
};

struct F64Trait {
  using Val = double;
  static bool matchType(Literal lit) { return lit.type == Type::f64; }
  static double getVal(Literal lit) { return lit.getf64(); }
};

struct FloatTrait {
  using Val = double;
  static bool matchType(Literal lit) { return lit.type.isFloat(); }
  static double getVal(Literal lit) { return lit.getFloat(); }
};

template<typename Trait> struct ConstMatcher {
  using Val = typename Trait::Val;

  template<typename Binder = std::nullptr_t, typename Expected = std::nullptr_t>
  static auto make(Binder binder = nullptr, Expected expected = nullptr) {
    return [=](Expression* expr) {
      auto* c = expr->dynCast<Const>();
      if (!c || !Trait::matchType(c->value)) {
        return false;
      }
      if constexpr (!std::same_as<Expected, std::nullptr_t>) {
        if (Trait::getVal(c->value) != expected) {
          return false;
        }
      }
      if constexpr (std::same_as<Binder, Const**>) {
        bind(binder, c);
      } else if constexpr (std::same_as<Binder, Literal*>) {
        bind(binder, c->value);
      } else if constexpr (std::same_as<Binder, Val*>) {
        bind(binder, Trait::getVal(c->value));
      }
      return true;
    };
  }

  auto operator()() const { return make(); }
  auto operator()(Val x) const { return make(nullptr, x); }
  // Disambiguate literal 0, which could otherwise be interpreted as a pointer.
  auto operator()(int x) const
    requires(!std::same_as<Val, int> && !std::same_as<Val, bool>)
  {
    return (*this)(Val(x));
  }
  auto operator()(Val* binder) const { return make(binder); }
  auto operator()(Literal* binder) const { return make(binder); }
  auto operator()(Const** binder) const { return make(binder); }
  auto operator()(Literal* binder, Val x) const { return make(binder, x); }
  auto operator()(Const** binder, Val x) const { return make(binder, x); }
};

template<typename Binder = std::nullptr_t, typename Expected = std::nullptr_t>
inline auto matchConstant(Binder binder = nullptr,
                          Expected expected = nullptr) {
  return [=](Expression* expr) {
    auto* c = expr->dynCast<Const>();
    if (!c) {
      return false;
    }
    if constexpr (!std::same_as<Expected, std::nullptr_t>) {
      if (!c->value.type.isNumber() ||
          Literal::makeFromInt32(expected, c->value.type) != c->value) {
        return false;
      }
    }
    if constexpr (std::same_as<Binder, Const**>) {
      bind(binder, c);
    } else if constexpr (std::same_as<Binder, Literal*>) {
      bind(binder, c->value);
    }
    return true;
  };
}

inline auto matchUnary(Unary** binder,
                       UnaryOp* opBinder,
                       std::predicate<Unary*> auto opPred,
                       Matcher auto sub) {
  return [=](Expression* expr) {
    auto* u = expr->dynCast<Unary>();
    if (!u || !opPred(u)) {
      return false;
    }
    bind(binder, u);
    bind(opBinder, u->op);
    return sub(u->value);
  };
}

inline auto matchBinary(Binary** binder,
                        BinaryOp* opBinder,
                        std::predicate<Binary*> auto opPred,
                        Matcher auto left,
                        Matcher auto right) {
  return [=](Expression* expr) {
    auto* b = expr->dynCast<Binary>();
    if (!b || !opPred(b)) {
      return false;
    }
    bind(binder, b);
    bind(opBinder, b->op);
    return left(b->left) && right(b->right);
  };
}

template<typename Binder = std::nullptr_t, typename TypeSpec = std::nullptr_t>
inline auto matchRefTest(Binder binder, TypeSpec typeSpec, Matcher auto ref) {
  return [=](Expression* expr) {
    auto* curr = expr->dynCast<RefTest>();
    if (!curr) {
      return false;
    }
    if constexpr (std::same_as<TypeSpec, Type>) {
      if (curr->castType != typeSpec) {
        return false;
      }
    }
    if constexpr (std::same_as<Binder, RefTest**>) {
      bind(binder, curr);
    }
    if constexpr (std::same_as<TypeSpec, Type*>) {
      bind(typeSpec, curr->castType);
    }
    return ref(curr->ref);
  };
}

} // namespace Internal

// Public matching API

inline constexpr Internal::ConstMatcher<Internal::BoolTrait> bval{};
inline constexpr Internal::ConstMatcher<Internal::I32Trait> i32{};
inline constexpr Internal::ConstMatcher<Internal::I64Trait> i64{};
inline constexpr Internal::ConstMatcher<Internal::F32Trait> f32{};
inline constexpr Internal::ConstMatcher<Internal::F64Trait> f64{};
inline constexpr Internal::ConstMatcher<Internal::IntTrait> ival{};
inline constexpr Internal::ConstMatcher<Internal::FloatTrait> fval{};

inline auto constant() { return Internal::matchConstant(); }
inline auto constant(int x) { return Internal::matchConstant(nullptr, x); }
inline auto constant(Literal* binder) {
  return Internal::matchConstant(binder);
}
inline auto constant(Const** binder) { return Internal::matchConstant(binder); }
inline auto constant(Literal* binder, int32_t x) {
  return Internal::matchConstant(binder, x);
}
inline auto constant(Const** binder, int32_t x) {
  return Internal::matchConstant(binder, x);
}

inline auto any(Expression** binder = nullptr) {
  return [=](Expression* expr) {
    Internal::bind(binder, expr);
    return true;
  };
}

inline auto unary(Matcher auto s) {
  return Internal::matchUnary(nullptr, nullptr, [](Unary*) { return true; }, s);
}
inline auto unary(Unary** binder, Matcher auto s) {
  return Internal::matchUnary(binder, nullptr, [](Unary*) { return true; }, s);
}
inline auto unary(UnaryOp* binder, Matcher auto s) {
  return Internal::matchUnary(nullptr, binder, [](Unary*) { return true; }, s);
}
inline auto unary(Unary** binder, UnaryOp op, Matcher auto s) {
  return Internal::matchUnary(
    binder, nullptr, [=](Unary* u) { return u->op == op; }, s);
}
inline auto unary(UnaryOp op, Matcher auto s) { return unary(nullptr, op, s); }
inline auto unary(Unary** binder, Abstract::Op op, Matcher auto s) {
  return Internal::matchUnary(
    binder,
    nullptr,
    [=](Unary* u) { return u->op == Abstract::getUnary(u->value->type, op); },
    s);
}
inline auto unary(Abstract::Op op, Matcher auto s) {
  return unary(nullptr, op, s);
}

inline auto binary(Matcher auto s1, Matcher auto s2) {
  return Internal::matchBinary(
    nullptr, nullptr, [](Binary*) { return true; }, s1, s2);
}
inline auto binary(Binary** binder, Matcher auto s1, Matcher auto s2) {
  return Internal::matchBinary(
    binder, nullptr, [](Binary*) { return true; }, s1, s2);
}
inline auto binary(BinaryOp* binder, Matcher auto s1, Matcher auto s2) {
  return Internal::matchBinary(
    nullptr, binder, [](Binary*) { return true; }, s1, s2);
}
inline auto
binary(Binary** binder, BinaryOp op, Matcher auto s1, Matcher auto s2) {
  return Internal::matchBinary(
    binder, nullptr, [=](Binary* b) { return b->op == op; }, s1, s2);
}
inline auto binary(BinaryOp op, Matcher auto s1, Matcher auto s2) {
  return binary(nullptr, op, s1, s2);
}
inline auto
binary(Binary** binder, Abstract::Op op, Matcher auto s1, Matcher auto s2) {
  return Internal::matchBinary(
    binder,
    nullptr,
    [=](Binary* b) { return b->op == Abstract::getBinary(b->left->type, op); },
    s1,
    s2);
}
inline auto binary(Abstract::Op op, Matcher auto s1, Matcher auto s2) {
  return binary(nullptr, op, s1, s2);
}

inline auto select(Select** binder,
                   Matcher auto ifTrue,
                   Matcher auto ifFalse,
                   Matcher auto condition) {
  return [=](Expression* expr) {
    auto* s = expr->dynCast<Select>();
    if (!s) {
      return false;
    }
    Internal::bind(binder, s);
    return ifTrue(s->ifTrue) && ifFalse(s->ifFalse) && condition(s->condition);
  };
}
inline auto
select(Matcher auto ifTrue, Matcher auto ifFalse, Matcher auto condition) {
  return select(nullptr, ifTrue, ifFalse, condition);
}

inline auto local() {
  return [](Expression* expr) { return expr->is<LocalGet>(); };
}
inline auto local(Index* binder) {
  return [=](Expression* expr) {
    auto* lg = expr->dynCast<LocalGet>();
    if (!lg) {
      return false;
    }
    Internal::bind(binder, lg->index);
    return true;
  };
}
inline auto local(LocalGet** binder) {
  return [=](Expression* expr) {
    auto* lg = expr->dynCast<LocalGet>();
    if (!lg) {
      return false;
    }
    Internal::bind(binder, lg);
    return true;
  };
}

inline auto if_(If** binder, Matcher auto cond, Matcher auto ifTrue) {
  return [=](Expression* expr) {
    auto* curr = expr->dynCast<If>();
    if (!curr || curr->ifFalse) {
      return false;
    }
    Internal::bind(binder, curr);
    return cond(curr->condition) && ifTrue(curr->ifTrue);
  };
}
inline auto if_(Matcher auto cond, Matcher auto ifTrue) {
  return if_(nullptr, cond, ifTrue);
}
inline auto
if_(If** binder, Matcher auto cond, Matcher auto ifTrue, Matcher auto ifFalse) {
  return [=](Expression* expr) {
    auto* curr = expr->dynCast<If>();
    if (!curr || !curr->ifFalse) {
      return false;
    }
    Internal::bind(binder, curr);
    return cond(curr->condition) && ifTrue(curr->ifTrue) &&
           ifFalse(curr->ifFalse);
  };
}
inline auto if_(Matcher auto cond, Matcher auto ifTrue, Matcher auto ifFalse) {
  return if_(nullptr, cond, ifTrue, ifFalse);
}

inline auto refIsNull(RefIsNull** binder, Matcher auto value) {
  return [=](Expression* expr) {
    auto* curr = expr->dynCast<RefIsNull>();
    if (!curr) {
      return false;
    }
    Internal::bind(binder, curr);
    return value(curr->value);
  };
}
inline auto refIsNull(Matcher auto value) { return refIsNull(nullptr, value); }

inline auto refTest(Matcher auto s) {
  return Internal::matchRefTest(nullptr, nullptr, s);
}
inline auto refTest(RefTest** binder, Matcher auto s) {
  return Internal::matchRefTest(binder, nullptr, s);
}
inline auto refTest(RefTest** binder, Type* typeBinder, Matcher auto s) {
  return Internal::matchRefTest(binder, typeBinder, s);
}
inline auto refTest(RefTest** binder, Type type, Matcher auto s) {
  return Internal::matchRefTest(binder, type, s);
}
inline auto refTest(Type* binder, Matcher auto s) {
  return Internal::matchRefTest(nullptr, binder, s);
}
inline auto refTest(Type type, Matcher auto s) {
  return Internal::matchRefTest(nullptr, type, s);
}

} // namespace wasm::Match

#endif // wasm_ir_match_h
