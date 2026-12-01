// SPDX-License-Identifier: AGPL-3.0-only
// mux.calls.relay -- libnice's TURN_TLS mode is not RFC TURN over TLS on
// all supported versions. Give it a loopback TCP tunnel whose upstream is
// genuine TLS, verified through the same trust rules as the Matrix client.
module;
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <openssl/ssl.h>
export module mux.calls.relay;

import std;
import splice;
import mux.net;

export namespace mux::calls {

// What the tunnel reaches its server through, where it is not straight:
// SOCKS5 (the server's name resolved by the proxy) or HTTP CONNECT.
namespace via {
struct socks5 {};
struct http {};
}  // namespace via
// What the tunnel carries to its server: TLS it makes itself (TURN over
// TLS), or the bytes as they are (TURN over TCP, reached through a proxy).
namespace over {
struct tls {};
struct plain {};
}  // namespace over
struct through {
  std::variant<via::socks5, via::http> way;
  std::string host;
  std::uint16_t port = 1080;
  std::optional<std::string> username;
  std::optional<std::string> password;
};
class turn_tls_tunnel {
 public:
  turn_tls_tunnel(std::string host, std::uint16_t port, std::optional<through> proxy = std::nullopt,
                  std::variant<over::tls, over::plain> carried = over::tls{})
      : host_(std::move(host)), port_(port), proxy_(std::move(proxy)), over_(carried), tls_(net::client_tls()),
        listener_(io_, {boost::asio::ip::address_v4::loopback(), 0}) {
    local_port_ = listener_.local_endpoint().port();
    boost::asio::co_spawn(io_, accept(), boost::asio::detached);
    worker_ = std::jthread([this] { io_.run(); });
  }
  turn_tls_tunnel(const turn_tls_tunnel&) = delete;
  turn_tls_tunnel& operator=(const turn_tls_tunnel&) = delete;
  ~turn_tls_tunnel() {
    io_.stop();
    worker_ = std::jthread();
  }
  [[nodiscard]] std::uint16_t port() const { return local_port_; }

 private:
  using tcp = boost::asio::ip::tcp;
  struct connection {
    tcp::socket local;
    boost::asio::ssl::stream<tcp::socket> remote;
    tcp::resolver resolver;
    boost::asio::steady_timer deadline;
    connection(tcp::socket socket, boost::asio::ssl::context& tls)
        : local(std::move(socket)), remote(local.get_executor(), tls),
          resolver(local.get_executor()), deadline(local.get_executor()) {}
    void close() {
      boost::system::error_code ignored;
      resolver.cancel();
      deadline.cancel();
      local.close(ignored);
      remote.lowest_layer().close(ignored);
    }
  };
  // The server's side of a connection: through its TLS, or the socket itself.
  struct tls_remote {
    auto& operator()(connection& peer) const { return peer.remote; }
  };
  struct plain_remote {
    auto& operator()(connection& peer) const { return peer.remote.next_layer(); }
  };
  template <class Remote>
  static boost::asio::awaitable<void> upload(std::shared_ptr<connection> peer, Remote remote) {
    try {
      std::array<unsigned char, 16 * 1024> bytes{};
      for (;;) {
        const auto size = co_await peer->local.async_read_some(boost::asio::buffer(bytes), boost::asio::use_awaitable);
        co_await boost::asio::async_write(remote(*peer), boost::asio::buffer(bytes.data(), size), boost::asio::use_awaitable);
      }
    } catch (const std::exception&) { peer->close(); }
  }
  template <class Remote>
  static boost::asio::awaitable<void> download(std::shared_ptr<connection> peer, Remote remote) {
    try {
      std::array<unsigned char, 16 * 1024> bytes{};
      for (;;) {
        const auto size = co_await remote(*peer).async_read_some(boost::asio::buffer(bytes), boost::asio::use_awaitable);
        co_await boost::asio::async_write(peer->local, boost::asio::buffer(bytes.data(), size), boost::asio::use_awaitable);
      }
    } catch (const std::exception&) { peer->close(); }
  }
  template <class Remote>
  boost::asio::awaitable<void> piped(std::shared_ptr<connection> peer, Remote remote) {
    peer->deadline.cancel();
    boost::asio::co_spawn(io_, upload(peer, remote), boost::asio::detached);
    co_await download(peer, remote);
  }
  boost::asio::awaitable<void> secured(std::shared_ptr<connection> peer) {
    if (!SSL_set_tlsext_host_name(peer->remote.native_handle(), host_.c_str()))
      throw std::runtime_error("Could not set TURN server TLS name");
    peer->remote.set_verify_mode(boost::asio::ssl::verify_peer);
    peer->remote.set_verify_callback(net::peer_verification{host_});
    co_await peer->remote.async_handshake(boost::asio::ssl::stream_base::client, boost::asio::use_awaitable);
    co_await this->piped(peer, tls_remote{});
  }
  boost::asio::awaitable<void> connect(std::shared_ptr<connection> peer) {
    try {
      peer->deadline.expires_after(std::chrono::seconds(15));
      peer->deadline.async_wait([peer](boost::system::error_code error) { if (!error) peer->close(); });
      // Through the account's proxy where it has one -- the proxy reached,
      // and asked for the server by its name -- never straight to it.
      if (proxy_) {
        const auto addresses = co_await peer->resolver.async_resolve(proxy_->host, std::to_string(proxy_->port), boost::asio::use_awaitable);
        co_await boost::asio::async_connect(peer->remote.next_layer(), addresses, boost::asio::use_awaitable);
        co_await std::visit([&](auto way) { return this->ask_proxy(peer->remote.next_layer(), way); }, proxy_->way);
      } else {
        const auto addresses = co_await peer->resolver.async_resolve(host_, std::to_string(port_), boost::asio::use_awaitable);
        co_await boost::asio::async_connect(peer->remote.next_layer(), addresses, boost::asio::use_awaitable);
      }
      co_await std::visit(spl::overloaded{[&](over::tls) { return this->secured(peer); },
                                          [&](over::plain) { return this->piped(peer, plain_remote{}); }},
                          over_);
    } catch (const std::exception&) { peer->close(); }
  }
  // SOCKS5 (RFC 1928, 1929): no authentication, or a name and a password
  // where it has them; then CONNECT to the server by its name.
  boost::asio::awaitable<void> ask_proxy(tcp::socket& socket, via::socks5) {
    const bool named = proxy_->username.has_value();
    const std::vector<unsigned char> hello = named ? std::vector<unsigned char>{5, 2, 0, 2} : std::vector<unsigned char>{5, 1, 0};
    co_await boost::asio::async_write(socket, boost::asio::buffer(hello), boost::asio::use_awaitable);
    std::array<unsigned char, 2> chosen{};
    co_await boost::asio::async_read(socket, boost::asio::buffer(chosen), boost::asio::use_awaitable);
    if (chosen[0] != 5 || (chosen[1] != 0 && chosen[1] != 2))
      throw std::runtime_error("the proxy refused every way in");
    if (chosen[1] == 2) {
      const std::string& user = *proxy_->username;
      const std::string pass = proxy_->password.value_or("");
      if (user.size() > 255 || pass.size() > 255)
        throw std::runtime_error("the proxy's name or password is too long");
      std::vector<unsigned char> login{1, static_cast<unsigned char>(user.size())};
      login.append_range(user | std::views::transform([](char c) { return static_cast<unsigned char>(c); }));
      login.push_back(static_cast<unsigned char>(pass.size()));
      login.append_range(pass | std::views::transform([](char c) { return static_cast<unsigned char>(c); }));
      co_await boost::asio::async_write(socket, boost::asio::buffer(login), boost::asio::use_awaitable);
      std::array<unsigned char, 2> answer{};
      co_await boost::asio::async_read(socket, boost::asio::buffer(answer), boost::asio::use_awaitable);
      if (answer[1] != 0)
        throw std::runtime_error("the proxy refused its name and password");
    }
    if (host_.size() > 255)
      throw std::runtime_error("the relay's name is too long for SOCKS5");
    std::vector<unsigned char> ask{5, 1, 0, 3, static_cast<unsigned char>(host_.size())};
    ask.append_range(host_ | std::views::transform([](char c) { return static_cast<unsigned char>(c); }));
    ask.push_back(static_cast<unsigned char>(port_ >> 8));
    ask.push_back(static_cast<unsigned char>(port_ & 0xff));
    co_await boost::asio::async_write(socket, boost::asio::buffer(ask), boost::asio::use_awaitable);
    std::array<unsigned char, 4> head{};
    co_await boost::asio::async_read(socket, boost::asio::buffer(head), boost::asio::use_awaitable);
    if (head[0] != 5 || head[1] != 0)
      throw std::runtime_error("the proxy did not reach the relay");
    // The address it bound, to be read past: IPv4, a name, or IPv6; and a port.
    std::size_t rest = 2;
    if (head[3] == 1)
      rest += 4;
    else if (head[3] == 4)
      rest += 16;
    else {
      std::array<unsigned char, 1> length{};
      co_await boost::asio::async_read(socket, boost::asio::buffer(length), boost::asio::use_awaitable);
      rest += length[0];
    }
    std::vector<unsigned char> past(rest);
    co_await boost::asio::async_read(socket, boost::asio::buffer(past), boost::asio::use_awaitable);
  }
  // HTTP CONNECT, with Basic authorization where it has a name.
  boost::asio::awaitable<void> ask_proxy(tcp::socket& socket, via::http) {
    const std::string target = std::format("{}:{}", host_, port_);
    std::string ask = std::format("CONNECT {} HTTP/1.1\r\nHost: {}\r\n", target, target);
    if (proxy_->username)
      ask += std::format("Proxy-Authorization: Basic {}\r\n", base64(*proxy_->username + ":" + proxy_->password.value_or("")));
    ask += "\r\n";
    co_await boost::asio::async_write(socket, boost::asio::buffer(ask), boost::asio::use_awaitable);
    boost::asio::streambuf answer;
    co_await boost::asio::async_read_until(socket, answer, "\r\n\r\n", boost::asio::use_awaitable);
    std::string head(boost::asio::buffers_begin(answer.data()), boost::asio::buffers_end(answer.data()));
    const auto line_end = head.find("\r\n");
    const std::string status = head.substr(0, line_end);
    if (status.size() < 12 || status.substr(9, 3) != "200")
      throw std::runtime_error("the proxy did not reach the relay: " + status);
  }
  [[nodiscard]] static std::string base64(std::string_view text) {
    static constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < text.size(); i += 3) {
      const std::size_t left = std::min<std::size_t>(3, text.size() - i);
      std::uint32_t chunk = 0;
      for (std::size_t j = 0; j < 3; ++j)
        chunk = (chunk << 8) | (j < left ? static_cast<unsigned char>(text[i + j]) : 0u);
      for (std::size_t j = 0; j < 4; ++j)
        out.push_back(j <= left ? kAlphabet[(chunk >> (18 - 6 * j)) & 0x3f] : '=');
    }
    return out;
  }
  boost::asio::awaitable<void> accept() {
    try {
      for (;;) {
        auto socket = co_await listener_.async_accept(boost::asio::use_awaitable);
        auto peer = std::make_shared<connection>(std::move(socket), tls_.context());
        boost::asio::co_spawn(io_, connect(std::move(peer)), boost::asio::detached);
      }
    } catch (const std::exception&) { /* The listener is stopped with its call. */ }
  }
  std::string host_;
  std::uint16_t port_;
  std::optional<through> proxy_;
  std::variant<over::tls, over::plain> over_;
  boost::asio::io_context io_;
  net::tls tls_;
  tcp::acceptor listener_;
  std::uint16_t local_port_ = 0;
  std::jthread worker_;
};
} // namespace mux::calls
