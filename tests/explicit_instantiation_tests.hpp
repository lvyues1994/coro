#pragma once

#include <memory>
#include <string>

#include "co2/async_generator.hpp"
#include "co2/generator.hpp"
#include "co2/optional.hpp"
#include "co2/result.hpp"
#include "co2/task.hpp"

namespace explicit_inst_test {

struct InstantiatedCopyOnly {
    int number;
    explicit InstantiatedCopyOnly(int const n) noexcept : number{n} {}
    InstantiatedCopyOnly(InstantiatedCopyOnly const&) noexcept = default;
    InstantiatedCopyOnly(InstantiatedCopyOnly&&) = delete;
};

// 前置声明的来源类型：一个翻译单元只见前置声明，另一个翻译单元见完整定义，两处必须生成一致的
// optional::operator= 行为。
struct CrossTuUnrelatedSource;

struct CrossTuThrowingMoveValue {
    int value;
    explicit CrossTuThrowingMoveValue(int const v) noexcept : value{v} {}
    CrossTuThrowingMoveValue(CrossTuUnrelatedSource const& src) noexcept;
    CrossTuThrowingMoveValue(CrossTuThrowingMoveValue const&) = delete;
    CrossTuThrowingMoveValue(CrossTuThrowingMoveValue&& other) noexcept(false);
};

struct CrossTuDerivedChild;

struct CrossTuBaseOwner {
    int value;
    std::shared_ptr<void> ownedChild;
    explicit CrossTuBaseOwner(int const v, std::shared_ptr<void> c = {}) noexcept
        : value{v}, ownedChild{std::move(c)} {}
    CrossTuBaseOwner(CrossTuBaseOwner const&) noexcept = default;
    CrossTuBaseOwner(CrossTuDerivedChild const& child) noexcept;
};

void assignUnrelatedWhenIncomplete(co2::optional<CrossTuThrowingMoveValue>& target,
                                   CrossTuUnrelatedSource const& src);
void assignUnrelatedWhenComplete(co2::optional<CrossTuThrowingMoveValue>& target,
                                 CrossTuUnrelatedSource const& src);

void assignDerivedWhenIncomplete(co2::optional<CrossTuBaseOwner>& owner,
                                 CrossTuDerivedChild const& child);
void assignDerivedWhenComplete(co2::optional<CrossTuBaseOwner>& owner,
                               CrossTuDerivedChild const& child);

} // namespace explicit_inst_test

extern template struct co2::Result<int>;
extern template struct co2::Result<std::string>;
extern template struct co2::Result<std::unique_ptr<int>>;
extern template struct co2::Result<explicit_inst_test::InstantiatedCopyOnly>;
extern template struct co2::optional<int>;
extern template struct co2::optional<std::string>;
extern template struct co2::optional<std::unique_ptr<int>>;
extern template struct co2::Task<int>;
extern template struct co2::Generator<int>;
extern template struct co2::AsyncGenerator<int>;
