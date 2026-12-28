#include "Listener.h"
#include "Session.h"

#include <asio.hpp>

using tcp = asio::ip::tcp;

Listener::Listener(asio::io_context& io, asio::io_context& logicIo, INetworkHandler& handler, uint16_t port)
	:io_(io), logicIo_(logicIo),handler_(handler), strand_(asio::make_strand(io)), acceptor_(strand_, tcp::endpoint(tcp::v4(), port), false)
{
}

void Listener::Start()
{
    spdlog::info("listening on port {}", acceptor_.local_endpoint().port());
    asio::post(strand_, [this] { DoAccept(); });   // accept를 "걸어 두기만" 하고 바로 반환. 실제 대기는 main의 io.run()
}

void Listener::DoAccept()
{
    acceptor_.async_accept(
        asio::make_strand(io_),
        [this](std::error_code ec, tcp::socket socket)
        {
            if (ec == asio::error::operation_aborted || !acceptor_.is_open())
            {
                return; // Stop됨. 닫히기 직전에 성공한 accept도 여기서 버린다.
            }
            if (!ec)
            {
                std::make_shared<Session>(std::move(socket),logicIo_,handler_, nextSessionId_++)->Start();
            }
            DoAccept();   // 다음 접속 대기. 이게 없으면 한 명만 받고 끝
        });
}

void Listener::Stop(std::function<void()> onClosed)
{
    asio::dispatch(strand_, [this, onClosed = std::move(onClosed)]
        {
            std::error_code ignore;
            acceptor_.close(ignore);
            onClosed();
        });
}
