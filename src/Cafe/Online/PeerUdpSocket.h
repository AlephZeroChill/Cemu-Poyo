#pragma once

// Cross-platform dual-stack (IPv6 + IPv4-mapped / IPv4 fallback) non-blocking UDP socket
// used by pre-match peer handshake protocols (S4MS, S4SK, S4PG, S4CP, S4SS).

#include "Common/socket.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Online
{
	struct UdpEndpoint
	{
		sockaddr_storage addr{};
		socklen_t len = 0;
	};

	class PeerUdpSocket
	{
	public:
		PeerUdpSocket() = default;
		~PeerUdpSocket();

		PeerUdpSocket(const PeerUdpSocket&) = delete;
		PeerUdpSocket& operator=(const PeerUdpSocket&) = delete;

		PeerUdpSocket(PeerUdpSocket&& other) noexcept;
		PeerUdpSocket& operator=(PeerUdpSocket&& other) noexcept;

		bool OpenDualStack(uint16_t localPort) noexcept;
		void Close() noexcept;

		bool IsOpen() const noexcept { return m_sock != INVALID_SOCKET; }
		bool IsV6() const noexcept { return m_isV6; }

		bool SendTo(const void* data, size_t len, const UdpEndpoint& dst) const noexcept;
		void Broadcast(const void* data, size_t len, const std::vector<UdpEndpoint>& dsts) const noexcept;
		int RecvFrom(void* buf, size_t cap, UdpEndpoint* fromOut = nullptr) const noexcept;
		void WaitReadable(int timeoutMs) const noexcept;

		static bool ResolveEndpoint(const std::string& rawIp, uint16_t port, bool sockIsV6, UdpEndpoint& out) noexcept;
		static void AppendEndpoints(const std::string& ip4, uint16_t port4,
		                            const std::string& ip6, uint16_t port6,
		                            bool sockIsV6, std::vector<UdpEndpoint>& out) noexcept;

	private:
		SOCKET m_sock = INVALID_SOCKET;
		bool m_isV6 = false;
	};
} // namespace Online
