# typed: true

T.reveal_type(TCPSocket.open("localhost", 80)) # error: Revealed type: `TCPSocket`
TCPSocket.open("localhost", "80", "localhost", 0)

res = TCPSocket.open("localhost", 80) do |socket|
  T.reveal_type(socket) # error: Revealed type: `TCPSocket`
  socket.read_nonblock(1)
  0
end
T.reveal_type(res) # error: Revealed type: `Integer`

TCPServer.open("localhost", 0) do |server|
  T.reveal_type(server) # error: Revealed type: `TCPServer`
end
