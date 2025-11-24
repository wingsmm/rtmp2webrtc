#include <cstdint>
#include <memory>
#include <boost/utility/string_view.hpp>
#include <boost/asio.hpp>
// 使用boost::asio的命名空间别名，方便后续使用
namespace net = boost::asio;
// 使用boost::asio::ip::tcp的命名空间别名，方便后续使用
using tcp = boost::asio::ip::tcp;

// SignalingServer 类，用于接受传入的连接并启动会话
class SignalingServer : public std::enable_shared_from_this<SignalingServer> {
 public:
  // 构造函数，初始化SignalingServer实例，需要传入一个io_context对象
  explicit SignalingServer(boost::asio::io_context& io_context);

  // 启动服务器，需要传入IP地址和端口号，返回启动是否成功
  bool Start(boost::string_view ip, uint16_t port);

 private:
  // 私有成员函数，用于处理新的连接请求
  void DoAccept();

  // 当有新的连接被接受时调用的回调函数
  // 参数ec表示错误代码，socket表示新接受的连接
  void OnAccept(boost::system::error_code ec, tcp::socket socket);

  // io_context对象的引用，用于I/O操作
  net::io_context& ioc_;

  // tcp::acceptor对象，用于接受传入的连接
  tcp::acceptor acceptor_;
};