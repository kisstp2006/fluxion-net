// SPDX-License-Identifier: BSD-2-Clause
<*
 Fluxion Net for C3: web requests through the C core (../fluxion_net.h), each
 on a worker thread of the client's, a few at a time, collected once a frame.
 Link fluxion_net_static (`zig build native`) and, on Windows, ws2_32 and
 secur32; or the shared fluxion_net.

 ```c3
 import fluxion::net;

 net::Client c = net::create()!;
 net::Request r = net::request("https://example.com/scores?game=1");
 c.send(&r)!;
 // Each frame:
 net::Done[8] done;
 foreach (&d : done[:c.update(&done)]) { use(d.response.bytes()); d.free(); }
 ```
*>
module fluxion::net;

const uint ABI_VERSION = 1;

const int OK = 0;
const int BAD_URL = 1;
const int NOT_SECURE = 2;
const int DNS = 3;
const int CONNECT = 4;
const int TLS = 5;
const int TIMEOUT = 6;
const int CANCELLED = 7;
const int TOO_LARGE = 8;
const int BROKEN = 9;
const int CANNOT_SAVE = 10;
const int OUT_OF_MEMORY = 11;

<* fx_net_header *>
struct Header
{
	ZString name;
	ZString value;
}

<* fx_net_options *>
struct Options
{
	uint max_running;
	uint allow_plain_http;
	ZString user_agent;
}

<* fx_net_request: copied when it is sent. *>
struct Request
{
	ZString method;
	ZString url;
	Header* headers;
	usz header_count;
	void* body;
	usz body_len;
	ZString content_type;
	uint timeout_ms;
	uint redirects;
	ulong max_body;
	ZString save_to;
}

<* fx_net_response: an answer, whatever its status. *>
struct Response
{
	uint status;
	uint header_count;
	Header* headers;
	char* body_ptr;
	ulong body_len;
	ulong size;
}

<* fx_net_done: a request that has ended; free it. *>
struct Done
{
	uint id;
	int error;
	ZString reason;
	Response response;
	void* storage;
}

<* fx_net_progress *>
struct Progress
{
	uint started;
	uint has_total;
	ulong received;
	ulong total;
}

typedef Client = void*;

extern fn uint fx_net_abi_version();
extern fn Options fx_net_options_default();
extern fn void fx_net_request_init(Request* request, ZString url);
extern fn Client fx_net_create(Options* options);
extern fn void fx_net_destroy(Client client);
extern fn uint fx_net_send(Client client, Request* request);
extern fn void fx_net_cancel(Client client, uint id);
extern fn CInt fx_net_get_progress(Client client, uint id, Progress* out);
extern fn usz fx_net_pending(Client client);
extern fn usz fx_net_update(Client client, Done* into, usz capacity);
extern fn void fx_net_done_free(Done* done);
extern fn ZString fx_net_header_find(Response* response, ZString name);
extern fn ZString fx_net_error_name(CInt error);

excuse { NO_MEMORY }

<* A client; null options for the defaults (4 at a time, https only). *>
fn Client? create(Options* options = null)
{
	Client c = fx_net_create(options);
	if (!c) return NO_MEMORY~;
	return c;
}

fn Options options() => fx_net_options_default();

<* GET, 30 s, 64 MiB into memory, 5 redirects. *>
fn Request request(ZString url)
{
	Request r;
	fx_net_request_init(&r, url);
	return r;
}

fn void Client.destroy(self) => fx_net_destroy(self);

<* Its id. *>
fn uint? Client.send(self, Request* request)
{
	uint id = fx_net_send(self, request);
	if (!id) return NO_MEMORY~;
	return id;
}

fn void Client.cancel(self, uint id) => fx_net_cancel(self, id);
fn usz Client.pending(self) => fx_net_pending(self);
fn bool Client.progress(self, uint id, Progress* out) => fx_net_get_progress(self, id, out) != 0;

<* What has ended, into `into`: how many. Once a frame. *>
fn usz Client.update(self, Done[] into) => fx_net_update(self, into.ptr, into.len);

fn void Done.free(&self) => fx_net_done_free(self);

fn char[] Response.bytes(&self) => self.body_ptr ? self.body_ptr[:(usz)self.body_len] : (char[]){};
fn ZString Response.header(&self, ZString name) => fx_net_header_find(self, name);

fn ZString error_name(int error) => fx_net_error_name(error);
