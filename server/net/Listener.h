#pragma once
#include <asio.hpp>
#include <cstdint>
#include <functional>
#include "INetworkHandler.h"

class Listener
{
public:
	Listener(asio::io_context& io,asio::io_context& logicIo,INetworkHandler& handler ,uint16_t port);
	
	void Start();
	
	// 어느 스레드에서 불러도 된다. 닫기는 strand에서 하므로 DoAccept와 겹치지 않는다.
	// onClosed: 닫은 뒤 strand에서 호출한다. io_context는 여기서 멈춰야 닫기 작업이 버려지지 않는다.
	void Stop(std::function<void()> onClosed);
private:
	void DoAccept();


private:
	asio::io_context& io_;
	asio::io_context& logicIo_;
	INetworkHandler& handler_;

	// acceptor_의 executor. accept 콜백과 Stop이 여기서 한 줄로 실행된다.
	asio::strand<asio::io_context::executor_type> strand_;
	asio::ip::tcp::acceptor acceptor_;


	uint64_t nextSessionId_ = 1;

};