// 回归护栏：历轮复审（codex 与人工）找到过的问题，各留一个最小场景钉住。
//
// 这份源文件编成三个可执行文件（见 CMakeLists.txt）：照常编译一份；GCC / Clang 下另以
// -fno-elide-constructors 编一份，C++14 允许不省略复制，临时对象的生存期问题只在这时
// 暴露；再以 -O0 编一份，引用绑定到只声明不定义的静态常量这类 ODR 使用，开了优化会被
// 内联掉，只有 -O0 才在链接时报出来。

#include <cstdlib>
#include <iostream>

#include "co2/as_result.hpp"
#include "co2/config.hpp"
#include "co2/coroutine.hpp"
#include "co2/sync_wait.hpp"

namespace {

void fail(char const* expression, int line) {
    std::cerr << "check failed at line " << line << ": " << expression << '\n';
    std::exit(EXIT_FAILURE);
}

#define CHECK(expression)                                                              \
    do {                                                                               \
        if (not(expression)) fail(#expression, __LINE__);                              \
    } while (false)

// ---- codex4#3：asResult 启动内层时的临时对象 ----
//
// 不省略复制时，launchInner 里 getAwaiter 交出的纯右值先物化成临时对象，内层从它移动
// 构造。临时对象的析构抛出时内层已经构造好，必须照样析构。

namespace launch_temporary {

int constructed = 0;
int destroyed = 0;
int throwingId = 0;

struct Awaiter {
    Awaiter() noexcept : id{++constructed} {}
    Awaiter(Awaiter&&) noexcept : id{++constructed} {}
    Awaiter(Awaiter const&) noexcept : id{++constructed} {}
    Awaiter& operator=(Awaiter const&) = delete;
    ~Awaiter() noexcept(false) {
        ++destroyed;
#if CO2_HAS_EXCEPTIONS
        if (id == throwingId) throw 42;
#endif
    }
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 7; }
    int id;
};

struct Producer {
    Awaiter operator_co_await() && { return Awaiter{}; }
};

} // namespace launch_temporary

void aThrowingLaunchTemporaryStillDestroysTheInnerAwaiter() {
    using namespace launch_temporary;
    // 先量出 getAwaiter 交出的结果是第几个构造的 Awaiter：省略复制时就是第一个、直接
    // 成为内层，没有临时对象；否则它是 launchInner 里那个临时对象，让它的析构抛出。
    constructed = 0;
    destroyed = 0;
    {
        auto&& awaiter = co2::detail::getAwaiter(Producer{});
        static_cast<void>(awaiter);
        CHECK(constructed >= 1);
    }
    int const resultId = constructed;
    CHECK(destroyed == constructed);

    constructed = 0;
    destroyed = 0;
    throwingId = resultId > 1 ? resultId : 0;
    auto const result = co2::syncWait(co2::asResult(Producer{}));
    throwingId = 0;
    CHECK(result.has_value());
#if CO2_HAS_EXCEPTIONS
    if (resultId > 1) {
        CHECK(result->hasError());
    } else {
        CHECK(result->hasValue() and result->value() == 7);
    }
#else
    CHECK(result->hasValue() and result->value() == 7);
#endif
    CHECK(destroyed == constructed);
}

} // namespace

int main() {
    aThrowingLaunchTemporaryStillDestroysTheInnerAwaiter();
    std::cout << "regression guard tests passed\n";
}
