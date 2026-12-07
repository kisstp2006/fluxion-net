// SPDX-License-Identifier: BSD-2-Clause
using System.Net;
using System.Net.Sockets;
using System.Text;
using Fluxion.Net;

static class Program
{
    static int checks;

    static void Check(bool condition, string what)
    {
        checks++;
        if (!condition) throw new Exception("check failed: " + what);
    }

    static Done Wait(Client c)
    {
        for (int i = 0; i < 1000; i++)
        {
            var done = c.Update(1);
            if (done.Count == 1) return done[0];
            Thread.Sleep(5);
        }
        throw new Exception("timed out");
    }

    /// <summary>A server on this machine: each connection's requests answered from the path.</summary>
    static int Serve()
    {
        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        new Thread(() =>
        {
            while (true)
            {
                var client = listener.AcceptTcpClient();
                new Thread(() =>
                {
                    using var s = client.GetStream();
                    var buffer = new byte[64 * 1024];
                    int have = 0;
                    while (true)
                    {
                        int end;
                        while ((end = Encoding.ASCII.GetString(buffer, 0, have).IndexOf("\r\n\r\n", StringComparison.Ordinal)) < 0)
                        {
                            int n = s.Read(buffer, have, buffer.Length - have);
                            if (n <= 0) return;
                            have += n;
                        }
                        string head = Encoding.ASCII.GetString(buffer, 0, end);
                        int length = 0;
                        foreach (var line in head.Split("\r\n"))
                            if (line.StartsWith("content-length:", StringComparison.OrdinalIgnoreCase)) length = int.Parse(line[15..].Trim());
                        while (have < end + 4 + length) have += s.Read(buffer, have, buffer.Length - have);
                        string target = head.Split(' ')[1];
                        byte[] body = target == "/hello" ? Encoding.ASCII.GetBytes("hi there") : buffer[(end + 4)..(end + 4 + length)];
                        string extra = target == "/hello" ? "x-test: yes\r\n" : "";
                        s.Write(Encoding.ASCII.GetBytes($"HTTP/1.1 200 OK\r\ncontent-length: {body.Length}\r\n{extra}\r\n"));
                        s.Write(body);
                        Array.Copy(buffer, end + 4 + length, buffer, 0, have - end - 4 - length);
                        have -= end + 4 + length;
                    }
                }) { IsBackground = true }.Start();
            }
        }) { IsBackground = true }.Start();
        return ((IPEndPoint)listener.LocalEndpoint).Port;
    }

    static int Main()
    {
        Check(Client.AbiVersion == 1, "abi");
        Check(Client.ErrorName(NetError.Timeout) == "Timeout", "error name");
        int port = Serve();

        using (var c = new Client(allowPlainHttp: true))
        {
            c.Send(new Request($"http://127.0.0.1:{port}/hello"));
            using (var hello = Wait(c))
            {
                Check(hello.Error == NetError.Ok && hello.Status == 200, "an answer");
                Check(hello.BodyText == "hi there" && hello.Size == 8, "its body");
                Check(hello.Header("X-Test") == "yes", "its header");
            }
            var echo = c.Send(new Request($"http://127.0.0.1:{port}/echo")
            {
                Method = "POST", Body = Encoding.UTF8.GetBytes("data=1"), ContentType = "text/plain",
                Headers = [new Header("x-game", "1")],
            });
            using (var d = Wait(c))
            {
                Check(d.Id == echo && d.BodyText == "data=1", "a body echoed");
            }
            Check(c.Pending == 0, "all collected");
        }

        using (var secure = new Client())
        {
            secure.Send(new Request($"http://127.0.0.1:{port}/hello"));
            using (var d = Wait(secure)) Check(d.Error == NetError.NotSecure, "plain http refused");
            secure.Send(new Request("not a url"));
            using (var d = Wait(secure)) Check(d.Error == NetError.BadUrl && d.Reason.Length > 0, "not a url");
        }

        using (var queued = new Client(maxRunning: 0, allowPlainHttp: true))
        {
            uint id = queued.Send(new Request($"http://127.0.0.1:{port}/hello"));
            Check(queued.GetProgress(id) is { Started: false }, "waiting its turn");
            queued.Cancel(id);
            using (var d = Wait(queued)) Check(d.Id == id && d.Error == NetError.Cancelled, "cancelled before it started");
            Check(queued.GetProgress(id) is null, "gone once collected");
        }

        Console.WriteLine($"Fluxion.Net: {checks} checks passed");
        return 0;
    }
}
