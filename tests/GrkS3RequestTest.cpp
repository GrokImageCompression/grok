/*
 *    Copyright (C) 2016-2026 Grok Image Compression Inc.
 *
 *    This source code is free software: you can redistribute it and/or  modify
 *    it under the terms of the GNU Affero General Public License, version 3,
 *    as published by the Free Software Foundation.
 *
 *    This source code is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    GNU Affero General Public License for more details.
 *
 *    You should have received a copy of the GNU Affero General Public License
 *    along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "grok.h"

namespace
{
struct AddressCase
{
  std::string endpoint;
  int8_t useVirtualHosting;
  std::string expectedUrl;
};

const AddressCase PROXIED_CASES[] = {
    {"", -1, "http://s3.us-east-1.amazonaws.com/bucket/key.jp2"},
    {"", 1, "http://bucket.s3.us-east-1.amazonaws.com/key.jp2"},
    {"http://localhost:9000", -1, "http://localhost:9000/bucket/key.jp2"},
    {"http://localhost:9000", 1, "http://bucket.localhost:9000/key.jp2"},
};

void discardLog(const char*, void*) {}

std::string receiveRequestedUrl(int listenDescriptor)
{
  int connectionDescriptor = accept(listenDescriptor, nullptr, nullptr);
  if(connectionDescriptor < 0)
    return "";
  std::string request;
  char buffer[1024];
  while(request.find("\r\n\r\n") == std::string::npos)
  {
    ssize_t received = recv(connectionDescriptor, buffer, sizeof(buffer), 0);
    if(received <= 0)
      break;
    request.append(buffer, (size_t)received);
  }
  const std::string response =
      "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  send(connectionDescriptor, response.data(), response.size(), MSG_NOSIGNAL);
  close(connectionDescriptor);

  size_t urlStart = request.find(' ') + 1;
  return request.substr(urlStart, request.find(' ', urlStart) - urlStart);
}

bool isExpectedUrlRequested(int listenDescriptor, const AddressCase& addressCase)
{
  std::string url;
  std::thread server([&] { url = receiveRequestedUrl(listenDescriptor); });

  grk_decompress_parameters params = {};
  grk_stream_params streamParams = {};
  streamParams.is_read_stream = true;
  streamParams.s3_use_https = -1;
  streamParams.s3_no_sign_request = true;
  streamParams.s3_use_virtual_hosting = addressCase.useVirtualHosting;
  snprintf(streamParams.s3_endpoint, sizeof(streamParams.s3_endpoint), "%s",
           addressCase.endpoint.c_str());
  snprintf(streamParams.file, sizeof(streamParams.file), "/vsis3/bucket/key.jp2");
  if(grk_object* codec = grk_decompress_init(&streamParams, &params))
    grk_object_unref(codec);
  server.join();

  if(url == addressCase.expectedUrl)
    return true;
  fprintf(stderr, "endpoint '%s', virtual hosting %d: requested '%s', expected '%s'\n",
          addressCase.endpoint.c_str(), addressCase.useVirtualHosting, url.c_str(),
          addressCase.expectedUrl.c_str());
  return false;
}
} // namespace

int main(void)
{
  for(const char* name : {"AWS_S3_ENDPOINT", "NO_PROXY", "no_proxy", "http_proxy", "ALL_PROXY",
                          "all_proxy"})
    unsetenv(name);
  setenv("AWS_REGION", "us-east-1", 1);

  grk_msg_handlers handlers = {};
  handlers.info_callback = discardLog;
  handlers.debug_callback = discardLog;
  handlers.trace_callback = discardLog;
  handlers.warn_callback = discardLog;
  handlers.error_callback = discardLog;
  grk_set_msg_handlers(handlers);

  int listenDescriptor = socket(AF_INET, SOCK_STREAM, 0);
  timeval acceptTimeout = {5, 0};
  setsockopt(listenDescriptor, SOL_SOCKET, SO_RCVTIMEO, &acceptTimeout, sizeof(acceptTimeout));
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t addressLength = sizeof(address);
  if(bind(listenDescriptor, (sockaddr*)&address, sizeof(address)) < 0 ||
     listen(listenDescriptor, 16) < 0 ||
     getsockname(listenDescriptor, (sockaddr*)&address, &addressLength) < 0)
  {
    perror("cannot listen on the loopback address");
    return 1;
  }
  const std::string port = std::to_string(ntohs(address.sin_port));

  int status = 0;
  // curl sends a proxy the whole url, so no request leaves the machine
  setenv("GRK_CURL_PROXY", ("http://127.0.0.1:" + port).c_str(), 1);
  for(const auto& addressCase : PROXIED_CASES)
  {
    if(!isExpectedUrlRequested(listenDescriptor, addressCase))
      status = 1;
  }

  // curl 8.21 fails on ipv6 urls behind an http proxy
  unsetenv("GRK_CURL_PROXY");
  const AddressCase ipv6Case = {"http://[::ffff:127.0.0.1]:" + port, -1, "/bucket/key.jp2"};
  if(!isExpectedUrlRequested(listenDescriptor, ipv6Case))
    status = 1;

  close(listenDescriptor);
  return status;
}
