# NeoBase

NeoBase 是 NeoDesk 与 NeoRtc 共享的第一方基础库（header-only，仅依赖标准库，C++20）。

当前内容：

- `include/neobase/result.h`：通用 `neobase::Result<T, E>`（含 `Result<void, E>` 特化）。

使用：

```cmake
target_link_libraries(my_target PRIVATE NeoBase::neobase)
```

```cpp
#include "neobase/result.h"

struct Error { int code; };

neobase::Result<int, Error> Parse() {
  return 42;                              // 值
  // return Error{1};                     // 错误
}

if (auto r = Parse(); r) {
  use(*r);
} else {
  use(r.error());
}
```

约定：

- C++20，公共头文件只依赖标准库；不引入第三方库。
- 错误类型 `E` 由使用方定义（NeoRtc 用自己的 `neortc::Error`，Neodesk 用业务错误类型）。
- `value()`/`operator*`/`operator->` 在错误状态下、`error()` 在成功状态下属于前置条件违背：debug 断言、release `std::abort()`；Result 本身不抛异常。
- 支持 move-only 的 `T` 和 `E`，支持 `Result<void, E>`。

测试：

```bash
cmake -S neobase -B build/neobase
cmake --build build/neobase
ctest --test-dir build/neobase --output-on-failure
```
