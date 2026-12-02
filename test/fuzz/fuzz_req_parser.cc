// 独立验证请求和响应的增量解析、消息边界及 EOF。
#include "http_parse.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

using namespace bronx::gateway;

static void read_message(HttpParser& parser, const char* data, size_t size, size_t step) {
    size_t pos = 0, end = 0;
    char block[113];
    while(!parser.hasError() && !parser.isDone()) {
        size_t produced = 0;
        size_t used = parser.isFinished()
            ? parser.readBody(data + pos, end - pos, block, sizeof(block), produced)
            : parser.execute(data + pos, end - pos);
        if(used > end - pos || produced > sizeof(block)) std::abort();
        pos += used;
        if(used || produced) continue;
        if(end == size) {
            parser.finishInput();
            if(!parser.isDone() && !parser.hasError()) std::abort();
            break;
        }
        end += std::min(step, size - end);
    }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if(!size) return 0;
    const char* wire = reinterpret_cast<const char*>(data);
    HttpReqParser req;
    HttpRespParser rsp(64 * 1024, (data[size - 1] & 1) != 0);
    read_message(req, wire, size, 1 + data[size - 1] % 43);
    read_message(rsp, wire, size, 1 + data[0] % 71);
    return 0;
}
