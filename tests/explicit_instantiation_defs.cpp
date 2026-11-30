#include "explicit_instantiation_tests.hpp"

// 本翻译单元在 CrossTuUnrelatedSource 与 CrossTuDerivedChild 仍为不完整类型时实例化
// optional::operator=。
namespace explicit_inst_test {

void assignUnrelatedWhenIncomplete(co2::optional<CrossTuThrowingMoveValue>& target,
                                   CrossTuUnrelatedSource const& src) {
    target = src;
}

void assignDerivedWhenIncomplete(co2::optional<CrossTuBaseOwner>& owner,
                                 CrossTuDerivedChild const& child) {
    owner = child;
}

auto failsWithIncompleteHookInOtherTu()
    CO2_BEG(MovableFromIncompleteFailureReturn, ()) {
    CO2_RETURN();
}
CO2_END

} // namespace explicit_inst_test

template struct co2::Result<int>;
template struct co2::Result<std::string>;
template struct co2::Result<std::unique_ptr<int>>;
template struct co2::Result<explicit_inst_test::InstantiatedCopyOnly>;
template struct co2::optional<int>;
template struct co2::optional<std::string>;
template struct co2::optional<std::unique_ptr<int>>;
template struct co2::Task<int>;
template struct co2::Generator<int>;
template struct co2::Generator<int (&)[3], int*>;
template struct co2::Generator<explicit_inst_test::CrossTuUnrelatedSource&,
                               explicit_inst_test::CrossTuUnrelatedSource*>;
template struct co2::AsyncGenerator<int>;
