/*
 * Copyright 2026 WebAssembly Community Group participants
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

#include "ir/match.h"
#include "literal.h"
#include "wasm-builder.h"
#include "gtest/gtest.h"

using namespace wasm;
using namespace wasm::Match;

namespace {

class MatchTest : public ::testing::Test {
protected:
  Module module;
  Builder builder{module};
};

TEST_F(MatchTest, Any) {
  Expression* builtNop = builder.makeNop();
  Expression* builtFence = builder.makeAtomicFence(MemoryOrder::SeqCst);

  EXPECT_TRUE(matches(builtNop, any()));
  EXPECT_TRUE(matches(builtFence, any()));

  Expression* expr = nullptr;
  EXPECT_TRUE(matches(builtNop, any(&expr)));
  EXPECT_EQ(expr, builtNop);
  EXPECT_TRUE(matches(builtFence, any(&expr)));
  EXPECT_EQ(expr, builtFence);
}

TEST_F(MatchTest, Constants) {
  Expression* i32Zero = builder.makeConst(Literal(int32_t(0)));
  Expression* i32One = builder.makeConst(Literal(int32_t(1)));
  Expression* i32Two = builder.makeConst(Literal(int32_t(2)));
  Expression* f32Zero = builder.makeConst(Literal(float(0)));
  Expression* f32One = builder.makeConst(Literal(float(1)));
  Expression* i64Zero = builder.makeConst(Literal(int64_t(0)));
  Expression* i64One = builder.makeConst(Literal(int64_t(1)));
  Expression* f64Zero = builder.makeConst(Literal(double(0)));
  Expression* f64One = builder.makeConst(Literal(double(1)));
  Expression* nop = builder.makeNop();

  // bval
  EXPECT_TRUE(matches(i32Zero, bval()));
  EXPECT_TRUE(matches(i32One, bval()));
  EXPECT_FALSE(matches(i32Two, bval()));
  EXPECT_FALSE(matches(f32Zero, bval()));
  EXPECT_FALSE(matches(i64Zero, bval()));
  EXPECT_FALSE(matches(f64Zero, bval()));
  EXPECT_FALSE(matches(nop, bval()));
  EXPECT_TRUE(matches(i32Zero, bval(false)));
  EXPECT_FALSE(matches(i32Zero, bval(true)));
  EXPECT_TRUE(matches(i32One, bval(true)));
  {
    bool val = false;
    EXPECT_TRUE(matches(i32One, bval(&val)));
    EXPECT_TRUE(val);
    EXPECT_FALSE(matches(i32Two, bval(&val)));
    EXPECT_TRUE(val);
  }

  // i32
  EXPECT_TRUE(matches(i32Zero, i32()));
  EXPECT_TRUE(matches(i32One, i32()));
  EXPECT_FALSE(matches(f32Zero, i32()));
  EXPECT_FALSE(matches(i64Zero, i32()));
  EXPECT_FALSE(matches(f64Zero, i32()));
  EXPECT_TRUE(matches(i32Zero, i32(0)));
  EXPECT_TRUE(matches(i32One, i32(1)));
  EXPECT_FALSE(matches(i32Zero, i32(1)));
  {
    int32_t val = 0;
    Literal lit;
    Const* c = nullptr;
    EXPECT_TRUE(matches(i32Two, i32(&val)));
    EXPECT_EQ(val, 2);
    EXPECT_TRUE(matches(i32Two, i32(&lit)));
    EXPECT_EQ(lit, Literal(int32_t(2)));
    EXPECT_TRUE(matches(i32Two, i32(&c)));
    EXPECT_EQ(c, i32Two);
  }

  // i64
  EXPECT_FALSE(matches(i32Zero, i64()));
  EXPECT_TRUE(matches(i64Zero, i64()));
  EXPECT_TRUE(matches(i64One, i64()));
  EXPECT_FALSE(matches(f64Zero, i64()));
  EXPECT_TRUE(matches(i64Zero, i64(0)));
  EXPECT_TRUE(matches(i64One, i64(int64_t(1))));
  EXPECT_FALSE(matches(i64Zero, i64(1)));
  {
    int64_t val = 0;
    EXPECT_TRUE(matches(i64One, i64(&val)));
    EXPECT_EQ(val, 1);
  }

  // ival
  EXPECT_TRUE(matches(i32Zero, ival()));
  EXPECT_TRUE(matches(i32One, ival()));
  EXPECT_FALSE(matches(f32Zero, ival()));
  EXPECT_TRUE(matches(i64Zero, ival()));
  EXPECT_TRUE(matches(i64One, ival()));
  EXPECT_FALSE(matches(f64Zero, ival()));
  EXPECT_TRUE(matches(i32Zero, ival(0)));
  EXPECT_TRUE(matches(i32One, ival(1)));
  EXPECT_TRUE(matches(i64One, ival(1)));
  EXPECT_FALSE(matches(i64Zero, ival(1)));
  EXPECT_FALSE(matches(f32One, ival(1)));
  {
    int64_t val = 0;
    Literal lit;
    Const* c = nullptr;
    Expression* i32FortyTwo = builder.makeConst(Literal(int32_t(42)));
    EXPECT_TRUE(matches(i32FortyTwo, ival(&val)));
    EXPECT_EQ(val, 42);
    EXPECT_TRUE(matches(i32FortyTwo, ival(&lit, 42)));
    EXPECT_EQ(lit, Literal(int32_t(42)));
    EXPECT_TRUE(matches(i32FortyTwo, ival(&c, 42)));
    EXPECT_EQ(c, i32FortyTwo);
    EXPECT_FALSE(matches(i32FortyTwo, ival(&c, 43)));
  }

  // f32
  EXPECT_FALSE(matches(i32Zero, f32()));
  EXPECT_TRUE(matches(f32Zero, f32()));
  EXPECT_TRUE(matches(f32One, f32()));
  EXPECT_FALSE(matches(f64Zero, f32()));
  EXPECT_TRUE(matches(f32Zero, f32(0)));
  EXPECT_TRUE(matches(f32One, f32(1.0f)));
  EXPECT_FALSE(matches(f32Zero, f32(1.0f)));
  {
    float val = 0;
    EXPECT_TRUE(matches(f32One, f32(&val)));
    EXPECT_EQ(val, 1.0f);
  }

  // f64
  EXPECT_FALSE(matches(f32Zero, f64()));
  EXPECT_TRUE(matches(f64Zero, f64()));
  EXPECT_TRUE(matches(f64One, f64()));
  EXPECT_TRUE(matches(f64Zero, f64(0)));
  EXPECT_TRUE(matches(f64One, f64(1.0)));
  EXPECT_FALSE(matches(f64Zero, f64(1.0)));
  {
    double val = 0;
    EXPECT_TRUE(matches(f64One, f64(&val)));
    EXPECT_EQ(val, 1.0);
  }

  // fval
  EXPECT_FALSE(matches(i32Zero, fval()));
  EXPECT_TRUE(matches(f32Zero, fval()));
  EXPECT_TRUE(matches(f32One, fval()));
  EXPECT_TRUE(matches(f64Zero, fval()));
  EXPECT_TRUE(matches(f64One, fval()));
  EXPECT_TRUE(matches(f32One, fval(1)));
  EXPECT_TRUE(matches(f64One, fval(1)));
  EXPECT_FALSE(matches(f64Zero, fval(1)));
  EXPECT_FALSE(matches(i32One, fval(1)));
  {
    double val = 0;
    Literal lit;
    Const* c = nullptr;
    Expression* f64FortyTwo = builder.makeConst(Literal(double(42)));
    EXPECT_TRUE(matches(f64FortyTwo, fval(&val)));
    EXPECT_EQ(val, 42.0);
    EXPECT_TRUE(matches(f64FortyTwo, fval(&lit, 42.0)));
    EXPECT_EQ(lit, Literal(double(42)));
    EXPECT_TRUE(matches(f64FortyTwo, fval(&c, 42.0)));
    EXPECT_EQ(c, f64FortyTwo);
  }

  // constant
  EXPECT_TRUE(matches(i32Zero, constant()));
  EXPECT_TRUE(matches(f64One, constant()));
  EXPECT_FALSE(matches(nop, constant()));
  EXPECT_FALSE(matches(i32Zero, constant(1)));
  EXPECT_TRUE(matches(i32One, constant(1)));
  EXPECT_TRUE(matches(f32One, constant(1)));
  EXPECT_TRUE(matches(i64One, constant(1)));
  EXPECT_TRUE(matches(f64One, constant(1)));
  EXPECT_FALSE(matches(f32Zero, constant(1)));
  {
    Literal lit;
    Const* c = nullptr;
    EXPECT_TRUE(matches(f32One, constant(&lit, 1)));
    EXPECT_EQ(lit, Literal(float(1)));
    EXPECT_TRUE(matches(f32One, constant(&c, 1)));
    EXPECT_EQ(c, f32One);
  }
}

TEST_F(MatchTest, Unary) {
  Expression* eqz32 =
    builder.makeUnary(EqZInt32, builder.makeConst(Literal(int32_t(0))));
  Expression* eqz64 =
    builder.makeUnary(EqZInt64, builder.makeConst(Literal(int64_t(0))));
  Expression* clz =
    builder.makeUnary(ClzInt32, builder.makeConst(Literal(int32_t(0))));
  Expression* nop = builder.makeNop();

  Unary* out = nullptr;
  UnaryOp op;

  EXPECT_TRUE(matches(clz, unary(any())));
  EXPECT_FALSE(matches(nop, unary(any())));
  EXPECT_TRUE(matches(eqz64, unary(&out, any())));
  EXPECT_EQ(out, eqz64);
  EXPECT_TRUE(matches(eqz32, unary(&op, any())));
  EXPECT_EQ(op, EqZInt32);

  out = nullptr;
  EXPECT_TRUE(matches(eqz32, unary(&out, EqZInt32, any())));
  EXPECT_EQ(out, eqz32);
  EXPECT_FALSE(matches(eqz64, unary(EqZInt32, any())));
  EXPECT_FALSE(matches(clz, unary(EqZInt32, any())));
  EXPECT_FALSE(matches(nop, unary(EqZInt32, any())));

  out = nullptr;
  EXPECT_TRUE(matches(eqz32, unary(&out, Abstract::EqZ, any())));
  EXPECT_EQ(out, eqz32);
  EXPECT_TRUE(matches(eqz64, unary(&out, Abstract::EqZ, any())));
  EXPECT_EQ(out, eqz64);
  EXPECT_FALSE(matches(clz, unary(Abstract::EqZ, any())));
  EXPECT_FALSE(matches(nop, unary(Abstract::EqZ, any())));
}

TEST_F(MatchTest, Binary) {
  Expression* eq32 = builder.makeBinary(EqInt32,
                                        builder.makeConst(Literal(int32_t(0))),
                                        builder.makeConst(Literal(int32_t(0))));
  Expression* eq64 = builder.makeBinary(EqInt64,
                                        builder.makeConst(Literal(int64_t(0))),
                                        builder.makeConst(Literal(int64_t(0))));
  Expression* add = builder.makeBinary(AddInt32,
                                       builder.makeConst(Literal(int32_t(0))),
                                       builder.makeConst(Literal(int32_t(0))));
  Expression* nop = builder.makeNop();

  Binary* out = nullptr;
  BinaryOp op;

  EXPECT_TRUE(matches(add, binary(any(), any())));
  EXPECT_FALSE(matches(nop, binary(any(), any())));
  EXPECT_TRUE(matches(eq64, binary(&out, any(), any())));
  EXPECT_EQ(out, eq64);
  EXPECT_TRUE(matches(eq32, binary(&op, any(), any())));
  EXPECT_EQ(op, EqInt32);

  out = nullptr;
  EXPECT_TRUE(matches(eq32, binary(&out, EqInt32, any(), any())));
  EXPECT_EQ(out, eq32);
  EXPECT_FALSE(matches(eq64, binary(EqInt32, any(), any())));
  EXPECT_FALSE(matches(add, binary(EqInt32, any(), any())));
  EXPECT_FALSE(matches(nop, binary(EqInt32, any(), any())));

  out = nullptr;
  EXPECT_TRUE(matches(eq32, binary(&out, Abstract::Eq, any(), any())));
  EXPECT_EQ(out, eq32);
  EXPECT_TRUE(matches(eq64, binary(&out, Abstract::Eq, any(), any())));
  EXPECT_EQ(out, eq64);
  EXPECT_FALSE(matches(add, binary(Abstract::Eq, any(), any())));
  EXPECT_FALSE(matches(nop, binary(Abstract::Eq, any(), any())));
}

TEST_F(MatchTest, Select) {
  auto zero = [&]() { return builder.makeConst(Literal(int32_t(0))); };
  auto one = [&]() { return builder.makeConst(Literal(int32_t(1))); };

  // NB: `makeSelect` takes the condition first for some reason
  Expression* leftOne = builder.makeSelect(zero(), one(), zero());
  Expression* rightOne = builder.makeSelect(zero(), zero(), one());
  Expression* condOne = builder.makeSelect(one(), zero(), zero());

  Select* out = nullptr;

  EXPECT_FALSE(matches(leftOne, select(&out, i32(0), i32(0), i32(0))));
  EXPECT_FALSE(matches(rightOne, select(&out, i32(0), i32(0), i32(0))));
  EXPECT_FALSE(matches(condOne, select(&out, i32(0), i32(0), i32(0))));

  EXPECT_TRUE(matches(leftOne, select(&out, i32(1), i32(0), i32(0))));
  EXPECT_EQ(out, leftOne);
  EXPECT_FALSE(matches(rightOne, select(i32(1), i32(0), i32(0))));
  EXPECT_FALSE(matches(condOne, select(i32(1), i32(0), i32(0))));

  EXPECT_FALSE(matches(leftOne, select(i32(0), i32(1), i32(0))));
  EXPECT_TRUE(matches(rightOne, select(&out, i32(0), i32(1), i32(0))));
  EXPECT_EQ(out, rightOne);
  EXPECT_FALSE(matches(condOne, select(i32(0), i32(1), i32(0))));

  EXPECT_FALSE(matches(leftOne, select(i32(0), i32(0), i32(1))));
  EXPECT_FALSE(matches(rightOne, select(i32(0), i32(0), i32(1))));
  EXPECT_TRUE(matches(condOne, select(&out, i32(0), i32(0), i32(1))));
  EXPECT_EQ(out, condOne);
}

TEST_F(MatchTest, Local) {
  Expression* lg = builder.makeLocalGet(3, Type::i32);
  Expression* nop = builder.makeNop();

  Index idx = 0;
  LocalGet* out = nullptr;

  EXPECT_TRUE(matches(lg, local()));
  EXPECT_FALSE(matches(nop, local()));
  EXPECT_TRUE(matches(lg, local(&idx)));
  EXPECT_EQ(idx, 3U);
  EXPECT_TRUE(matches(lg, local(&out)));
  EXPECT_EQ(out, lg);
}

TEST_F(MatchTest, If) {
  auto zero = [&]() { return builder.makeConst(Literal(int32_t(0))); };
  auto one = [&]() { return builder.makeConst(Literal(int32_t(1))); };

  Expression* ifNoElse = builder.makeIf(one(), zero());
  Expression* ifWithElse = builder.makeIf(one(), zero(), one());
  Expression* nop = builder.makeNop();

  If* out = nullptr;
  If** outPtr = &out;

  EXPECT_TRUE(matches(ifNoElse, if_(i32(1), i32(0))));
  EXPECT_TRUE(matches(ifNoElse, if_(&out, i32(1), i32(0))));
  EXPECT_EQ(out, ifNoElse);
  out = nullptr;
  EXPECT_TRUE(matches(ifNoElse, if_(outPtr, i32(1), i32(0))));
  EXPECT_EQ(out, ifNoElse);
  EXPECT_FALSE(matches(ifNoElse, if_(i32(0), i32(0))));
  EXPECT_FALSE(matches(ifNoElse, if_(i32(1), i32(1))));
  EXPECT_FALSE(matches(ifNoElse, if_(any(), any(), any())));
  EXPECT_FALSE(matches(ifNoElse, if_(&out, any(), any(), any())));

  out = nullptr;
  EXPECT_FALSE(matches(ifWithElse, if_(any(), any())));
  EXPECT_FALSE(matches(ifWithElse, if_(&out, any(), any())));
  EXPECT_TRUE(matches(ifWithElse, if_(i32(1), i32(0), i32(1))));
  EXPECT_TRUE(matches(ifWithElse, if_(&out, i32(1), i32(0), i32(1))));
  EXPECT_EQ(out, ifWithElse);
  EXPECT_FALSE(matches(ifWithElse, if_(i32(0), i32(0), i32(1))));
  EXPECT_FALSE(matches(ifWithElse, if_(i32(1), i32(1), i32(1))));
  EXPECT_FALSE(matches(ifWithElse, if_(i32(1), i32(0), i32(0))));

  EXPECT_FALSE(matches(nop, if_(any(), any())));
  EXPECT_FALSE(matches(nop, if_(any(), any(), any())));
}

TEST_F(MatchTest, RefIsNull) {
  Expression* refNull = builder.makeRefNull(HeapType::none);
  Expression* isNull = builder.makeRefIsNull(refNull);
  Expression* nop = builder.makeNop();

  RefIsNull* out = nullptr;
  Expression* val = nullptr;

  EXPECT_TRUE(matches(isNull, refIsNull(any(&val))));
  EXPECT_EQ(val, refNull);
  val = nullptr;
  EXPECT_TRUE(matches(isNull, refIsNull(&out, any(&val))));
  EXPECT_EQ(out, isNull);
  EXPECT_EQ(val, refNull);
  EXPECT_FALSE(matches(isNull, refIsNull(i32(0))));
  EXPECT_FALSE(matches(nop, refIsNull(any())));
}

TEST_F(MatchTest, RefTest) {
  Expression* ref = builder.makeLocalGet(0, Type(HeapType::any, Nullable));
  Type nonNullEq = Type(HeapType::eq, NonNullable);
  Type nullEq = Type(HeapType::eq, Nullable);
  Expression* testNonNull = builder.makeRefTest(ref, nonNullEq);
  Expression* testNull = builder.makeRefTest(ref, nullEq);
  Expression* nop = builder.makeNop();

  RefTest* out = nullptr;
  Type typeOut = Type::none;
  Expression* val = nullptr;

  EXPECT_TRUE(matches(testNonNull, refTest(any(&val))));
  EXPECT_EQ(val, ref);

  val = nullptr;
  EXPECT_TRUE(matches(testNonNull, refTest(&out, any(&val))));
  EXPECT_EQ(out, testNonNull);
  EXPECT_EQ(val, ref);

  val = nullptr;
  EXPECT_TRUE(matches(testNonNull, refTest(&typeOut, any(&val))));
  EXPECT_EQ(typeOut, nonNullEq);
  EXPECT_EQ(val, ref);

  val = nullptr;
  EXPECT_TRUE(matches(testNonNull, refTest(nonNullEq, any(&val))));
  EXPECT_EQ(val, ref);
  EXPECT_FALSE(matches(testNull, refTest(nonNullEq, any())));
  EXPECT_TRUE(matches(testNull, refTest(nullEq, any())));

  out = nullptr;
  typeOut = Type::none;
  val = nullptr;
  EXPECT_TRUE(matches(testNull, refTest(&out, &typeOut, any(&val))));
  EXPECT_EQ(out, testNull);
  EXPECT_EQ(typeOut, nullEq);
  EXPECT_EQ(val, ref);

  out = nullptr;
  val = nullptr;
  EXPECT_TRUE(matches(testNonNull, refTest(&out, nonNullEq, any(&val))));
  EXPECT_EQ(out, testNonNull);
  EXPECT_EQ(val, ref);
  EXPECT_FALSE(matches(testNull, refTest(&out, nonNullEq, any())));

  EXPECT_FALSE(matches(nop, refTest(any())));
}

TEST_F(MatchTest, CustomMatcher) {
  auto isNop = [](Expression* expr) { return expr->is<Nop>(); };
  Expression* nop = builder.makeNop();
  Expression* zero = builder.makeConst(Literal(int32_t(0)));
  Expression* bin = builder.makeBinary(AddInt32, nop, zero);

  EXPECT_TRUE(matches(nop, isNop));
  EXPECT_FALSE(matches(zero, isNop));
  EXPECT_TRUE(matches(bin, binary(AddInt32, isNop, i32(0))));
}

} // namespace
