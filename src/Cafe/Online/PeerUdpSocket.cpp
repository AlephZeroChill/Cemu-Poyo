#include "Cafe/Online/PeerUdpSocket.h"

#include <cstring>

#if BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace Online
{
	namespace
	{
		void SetNonBlocking(SOCKET sock) noexcept
		{
#if defined(_WIN32)
			u_long nb = 1;
			::ioctlsocket(sock, FIONBIO, &nb);
#elif BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
			::fcntl(sock, F_SETFL, O_NONBLOCK);
#endif
		}
	} // namespace

	PeerUdpSocket::~PeerUdpSocket()
	{
		Close();
	}

	PeerUdpSocket::PeerUdpSocket(PeerUdpSocket&& other) noexcept
		: m_sock(other.m_sock), m_isV6(other.m_isV6)
	{
		other.m_sock = INVALID_SOCKET;
		other.m_isV6 = false;
	}

	PeerUdpSocket& PeerUdpSocket::operator=(PeerUdpSocket&& other) noexcept
	{
		if (this != &other)
		{
			Close();
			m_sock = other.m_sock;
			m_isV6 = other.m_isV6;
			other.m_sock = INVALID_SOCKET;
			other.m_isV6 = false;
		}
		return *this;
	}

	void PeerUdpSocket::Close() noexcept
	{
		if (m_sock != INVALID_SOCKET)
		{
			closesocket(m_sock);
			m_sock = INVALID_SOCKET;
		}
		m_isV6 = false;
	}

	bool PeerUdpSocket::OpenDualStack(uint16_t localPort) noexcept
	{
		Close();
		SOCKET sock = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
		if (sock != INVALID_SOCKET)
		{
			int reuse = 1;
			::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
			int v6only = 0;
			::setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
			sockaddr_in6 bindAddr6{};
			bindAddr6.sin6_family = AF_INET6;
			bindAddr6.sin6_addr = in6addr_any;
			bindAddr6.sin6_port = htons(localPort);
			if (::bind(sock, reinterpret_cast<const sockaddr*>(&bindAddr6), sizeof(bindAddr6)) == 0)
			{
				SetNonBlocking(sock);
				m_sock = sock;
				m_isV6 = true;
				return true;
			}
			closesocket(sock);
		}

		sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (sock == INVALID_SOCKET)
			return false;
		int reuse = 1;
		::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = INADDR_ANY;
		bindAddr.sin_port = htons(localPort);
		if (::bind(sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) != 0)
		{
			closesocket(sock);
			return false;
		}
		SetNonBlocking(sock);
		m_sock = sock;
		m_isV6 = false;
		return true;
	}

	bool PeerUdpSocket::SendTo(const void* data, size_t len, const UdpEndpoint& dst) const noexcept
	{
		if (m_sock == INVALID_SOCKET || !data || len == 0 || dst.len == 0)
			return false;
		const int sent = ::sendto(m_sock, reinterpret_cast<const char*>(data), static_cast<int>(len), 0,
		                          reinterpret_cast<const sockaddr*>(&dst.addr), dst.len);
		return sent == static_cast<int>(len);
	}

	void PeerUdpSocket::Broadcast(const void* data, size_t len, const std::vector<UdpEndpoint>& dsts) const noexcept
	{
		if (m_sock == INVALID_SOCKET || !data || len == 0)
			return;
		for (const auto& dst : dsts)
			SendTo(data, len, dst);
	}

	int PeerUdpSocket::RecvFrom(void* buf, size_t cap, UdpEndpoint* fromOut) const noexcept
	{
		if (m_sock == INVALID_SOCKET || !buf || cap == 0)
			return -1;
		sockaddr_storage from{};
		socklen_t fromLen = sizeof(from);
		const int n = ::recvfrom(m_sock, reinterpret_cast<char*>(buf), static_cast<int>(cap), 0,
		                         reinterpret_cast<sockaddr*>(&from), &fromLen);
		if (n > 0 && fromOut)
		{
			fromOut->addr = from;
			fromOut->len = fromLen;
		}
		return n;
	}

	void PeerUdpSocket::WaitReadable(int timeoutMs) const noexcept
	{
		if (m_sock == INVALID_SOCKET)
			return;
#if defined(_WIN32)
		WSAPOLLFD pfd{};
		pfd.fd = m_sock;
		pfd.events = POLLRDNORM;
		::WSAPoll(&pfd, 1, timeoutMs);
#elif BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
		pollfd pfd{ m_sock, POLLIN, 0 };
		::poll(&pfd, 1, timeoutMs);
#endif
	}

	bool PeerUdpSocket::ResolveEndpoint(const std::string& rawIp, uint16_t port, bool sockIsV6, UdpEndpoint& out) noexcept
	{
		if (rawIp.empty() || port == 0)
			return false;
		std::string ip = rawIp;
		if (ip.size() >= 2 && ip.front() == '[' && ip.back() == ']')
			ip = ip.substr(1, ip.size() - 2);
		std::memset(&out.addr, 0, sizeof(out.addr));
		out.len = 0;

		in6_addr v6{};
		if (::inet_pton(AF_INET6, ip.c_str(), &v6) == 1)
		{
			if (!sockIsV6)
				return false;
			auto* s6 = reinterpret_cast<sockaddr_in6*>(&out.addr);
			s6->sin6_family = AF_INET6;
			s6->sin6_port = htons(port);
			s6->sin6_addr = v6;
			out.len = sizeof(sockaddr_in6);
			return true;
		}

		in_addr v4{};
		if (::inet_pton(AF_INET, ip.c_str(), &v4) == 1)
		{
			if (sockIsV6)
			{
				auto* s6 = reinterpret_cast<sockaddr_in6*>(&out.addr);
				s6->sin6_family = AF_INET6;
				s6->sin6_port = htons(port);
				s6->sin6_addr.s6_addr[10] = 0xFF;
				s6->sin6_addr.s6_addr[11] = 0xFF;
				std::memcpy(s6->sin6_addr.s6_addr + 12, &v4.s_addr, 4);
				out.len = sizeof(sockaddr_in6);
			}
			else
			{
				auto* s4 = reinterpret_cast<sockaddr_in*>(&out.addr);
				s4->sin_family = AF_INET;
				s4->sin_port = htons(port);
				s4->sin_addr = v4;
				out.len = sizeof(sockaddr_in);
			}
			return true;
		}
		return false;
	}

	void PeerUdpSocket::AppendEndpoints(const std::string& ip4, uint16_t port4,
	                                    const std::string& ip6, uint16_t port6,
	                                    bool sockIsV6, std::vector<UdpEndpoint>& out) noexcept
	{
		UdpEndpoint ep{};
		if (!ip4.empty() && port4 != 0 && ResolveEndpoint(ip4, port4, sockIsV6, ep))
			out.push_back(ep);
		if (!ip6.empty() && port6 != 0 && (ip6 != ip4 || port6 != port4) &&
		    ResolveEndpoint(ip6, port6, sockIsV6, ep))
			out.push_back(ep);
	}
} // namespace Online
