# Beast HTTP 白盒测试

`test_http` 直接编译生产代码里的 HTTP parser、消息对象、writer、BodyReader、InBuf 和 InBuf 使用的内存池。独立 CMake 工程使用 Boost 1.92.0。

## 测试边界

| 边界 | 入口与断言 |
| --- | --- |
| 上边界 | 测试直接调用 `HttpReqParser`、`HttpRespParser`、`GwRequest`、`GwResponse`、`BodyReader`、`InBuf`、`HttpWriter` 和 `SendHttp*`。断言消息字段、分帧、错误、消费量、完成状态和精确输出字节。路由、中间件、鉴权、连接生命周期和上游调度位于该边界之外。 |
| 下边界 | 输入是内存字节或脚本化 `BxSocket::recv` 返回值，输出交给内存发送回调。Beast 的解析和序列化使用真实实现。真实 socket、TLS、hook、协程调度及 `SendAll` 位于该边界之外。 |
| 构建边界 | 入口为 `cmake -S http_test`，唯一目标为 `test_http`，产物位于指定构建目录。 |

## 用例

| 文件 | 验证项 |
| --- | --- |
| `test_parse.cpp` | HTTP/1.0 和 1.1，请求方法与目标，Host 和重复字段，头/正文切分点，粘连尾部，CL、chunked 和 EOF 定界，HEAD/1xx/204/304，正文及头部上限，chunk 扩展，8 KiB 长度行及 trailer 行边界，trailer 字段数和隔离，截断、畸形输入，以及 8 MiB 以上的响应流。 |
| `test_write.cpp` | 请求行、状态行和重复响应字段，纯头输出，等值 CL 规范化，无正文语义，固定长度、chunked 和关闭定界输出，二进制正文、逐字节消费、部分发送、发送失败、超量/不足与终止块唯一性。 |
| `test_body.cpp` | 缓冲区压缩、扩容、缩容、头结束定位，正文优先消费存量字节、限块和按需补读，后续消息留存，EOF 与超时/取消/系统 I/O 错误的区分。 |

## 运行

在仓库根目录执行。

```bash
cmake -S http_test -B build-http-test -DCMAKE_BUILD_TYPE=Debug
cmake --build build-http-test --target test_http --parallel 3
./build-http-test/test_http
```

ASan 和 UBSan 使用单独的构建目录。

```bash
cmake -S http_test -B build-http-test-asan -DCMAKE_BUILD_TYPE=Debug \
  -DBRONX_SANITIZE=address,undefined
cmake --build build-http-test-asan --target test_http --parallel 2
./build-http-test-asan/test_http
```
