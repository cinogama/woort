# TODO

* IRv2 的已知闭包调用（`call_value` 的被调方是 `woort_IRv2_const_closure()` 或 `mk_closure()` 的结果）的去虚化与内联：现在只有直接调用（`call`）会内联，经闭包的调用即使被调方在编译期已知也照常走 `CALLS`。
