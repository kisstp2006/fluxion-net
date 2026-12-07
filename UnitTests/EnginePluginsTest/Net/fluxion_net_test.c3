// SPDX-License-Identifier: BSD-2-Clause
// The C3 module: what is refused before anything is sent, and a request
// cancelled while it waits its turn. Run with `zig build test-c3 -Dc3c=<path>`.
module fluxion::net::tests;
import fluxion::net;
import std::core::test;

fn net::Done wait(net::Client c)
{
	net::Done[1] done;
	for (int i = 0; i < 50_000_000; i++)
	{
		if (c.update(&done) == 1) return done[0];
	}
	unreachable("nothing came back");
}

fn void refused() @test
{
	net::Client c = net::create()!!;
	defer c.destroy();
	net::Request r = net::request("http://127.0.0.1:9/");
	c.send(&r)!!;
	net::Done d = wait(c);
	assert(d.error == net::NOT_SECURE);
	d.free();
	r = net::request("not a url");
	c.send(&r)!!;
	d = wait(c);
	assert(d.error == net::BAD_URL && net::error_name(d.error).str_view() == "BadUrl");
	d.free();
}

fn void cancelled_while_waiting() @test
{
	net::Options o = net::options();
	o.max_running = 0;
	o.allow_plain_http = 1;
	net::Client c = net::create(&o)!!;
	defer c.destroy();
	net::Request r = net::request("http://127.0.0.1:9/");
	uint id = c.send(&r)!!;
	net::Progress p;
	assert(c.progress(id, &p) && !p.started && c.pending() == 1);
	c.cancel(id);
	net::Done d = wait(c);
	assert(d.id == id && d.error == net::CANCELLED && d.response.bytes().len == 0);
	d.free();
	assert(c.pending() == 0);
}
