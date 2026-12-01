#include "sock_stream.h"
#include "fiber.h"



namespace bronx{

// 构造函数
BxSocketStream::BxSocketStream(BxSocket::ptr sock, bool ownner)
    : socket_(sock)
    , ownner_(ownner){
}

// 析构函数，如果ownner==true，则对socket进行close
BxSocketStream::~BxSocketStream(){
    if(socket_ && ownner_){
        socket_->close();
    }
}

// 从 socket 读,转手交给 BxSocket::recv。>0 字节数,=0 对端关闭,<0 出错(没连接就 ENOTCONN)。
// 上层 read 最底层就落到这,没数据时在这让出协程。
int BxSocketStream::read(void* buffer, size_t length){
    if(!isConnected()){
        // 未连接:置明确 errno,保证"返回<0必有可辨原因"的契约(见 stream.h)
        SetFiberErrno(ENOTCONN);
        return -1;
    }
    // 调用Socket::recv
    return socket_->recv(buffer, length);
}

// 往 socket 写,转手交给 BxSocket::send。>0 已写字节数,<0 出错(没连接就 ENOTCONN)。
// 上层 write 最底层就落到这,发送缓冲满时在这让出协程。
int BxSocketStream::write(const void* buffer, size_t length){
    if(!isConnected()){
        SetFiberErrno(ENOTCONN);
        return -1;
    }
    return socket_->send(buffer, length);
}

// 关闭流
void BxSocketStream::close() {
    if(socket_){
        socket_->close();
    }
}

// 返回是否连接
bool BxSocketStream::isConnected() const {
    return socket_ && socket_->isConnected();
}

}
