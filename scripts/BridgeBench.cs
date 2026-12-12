// Paper-free TCP sink and sender used by bench_bridge.ps1.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

public sealed class BenchSinkSessionResult
{
    public bool Accepted;
    public bool Completed;
    public long BytesReceived;
    public string Sha256;
    public long DrainMs;
    public double DrainKBps;
    public long TotalMs;
    public bool PjlSent;
    public string Error;
}

public sealed class BenchSendResult
{
    public bool Connected;
    public bool Completed;
    public long BytesSent;
    public string Sha256;
    public long SendMs;
    public long ReleaseMs;
    public double IngestKBps;
    public byte[] ReplyBytes;
    public string ReplyText;
    public string Error;
}

public sealed class Esp32BridgeBench : IDisposable
{
    private readonly TcpListener _listener;
    private readonly int _port;
    private volatile bool _disposed;

    public Esp32BridgeBench(string bindIp, int port)
    {
        _port = port;
        _listener = new TcpListener(IPAddress.Parse(bindIp), port);
        _listener.Server.SetSocketOption(SocketOptionLevel.Socket, SocketOptionName.ReuseAddress, true);
        _listener.Start(4);
    }

    public int Port { get { return _port; } }

    public static byte[] GeneratePayload(int totalBytes, uint seed, byte[] trailingBytes)
    {
        byte[] data = new byte[totalBytes];
        uint x = seed == 0 ? 0x243F6A88u : seed;
        int i = 0;
        while (i + 4 <= totalBytes)
        {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            data[i] = (byte)(x & 0xFF);
            data[i + 1] = (byte)((x >> 8) & 0xFF);
            data[i + 2] = (byte)((x >> 16) & 0xFF);
            data[i + 3] = (byte)((x >> 24) & 0xFF);
            i += 4;
        }
        while (i < totalBytes)
        {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            data[i++] = (byte)(x & 0xFF);
        }
        if (trailingBytes != null && trailingBytes.Length > 0 && trailingBytes.Length <= totalBytes)
        {
            Buffer.BlockCopy(trailingBytes, 0, data, totalBytes - trailingBytes.Length, trailingBytes.Length);
        }
        return data;
    }

    public static string ComputeSha256Hex(byte[] data)
    {
        using (SHA256 sha = SHA256.Create())
        {
            return BytesToHex(sha.ComputeHash(data));
        }
    }

    private static string BytesToHex(byte[] hash)
    {
        StringBuilder sb = new StringBuilder(hash.Length * 2);
        for (int i = 0; i < hash.Length; i++)
        {
            sb.Append(hash[i].ToString("x2"));
        }
        return sb.ToString();
    }

    public Task<BenchSinkSessionResult> StartSinkSessionAsync(
        ManualResetEventSlim releaseDrain,
        int throttleKBps,
        int recvBufBytes,
        int timeoutMs,
        byte[] pjlReply,
        int pjlReplyAfterBytes,
        CancellationToken cancelToken)
    {
        return Task.Run(() =>
        {
            BenchSinkSessionResult res = new BenchSinkSessionResult();
            Stopwatch totalSw = Stopwatch.StartNew();
            TcpClient client = null;
            try
            {
                Task<TcpClient> acceptTask = _listener.AcceptTcpClientAsync();
                if (!acceptTask.Wait(timeoutMs, cancelToken))
                {
                    res.Error = "Timed out waiting for ESP32 bridge to connect to local sink";
                    return res;
                }
                client = acceptTask.Result;
                res.Accepted = true;
                client.NoDelay = true;
                if (recvBufBytes > 0)
                {
                    client.ReceiveBufferSize = recvBufBytes;
                }
                client.ReceiveTimeout = timeoutMs;
                client.SendTimeout = 5000;

                if (releaseDrain != null)
                {
                    if (!releaseDrain.Wait(timeoutMs, cancelToken))
                    {
                        res.Error = "Timed out waiting for releaseDrain signal";
                        return res;
                    }
                }

                NetworkStream stream = client.GetStream();
                byte[] buf = new byte[16384];
                Stopwatch drainSw = Stopwatch.StartNew();
                long total = 0;
                bool pjlSent = false;

                using (SHA256 sha = SHA256.Create())
                {
                    while (!cancelToken.IsCancellationRequested)
                    {
                        if (totalSw.ElapsedMilliseconds > timeoutMs)
                        {
                            res.Error = "Sink read timeout";
                            break;
                        }
                        int n = stream.Read(buf, 0, buf.Length);
                        if (n <= 0)
                        {
                            res.Completed = true;
                            break;
                        }
                        sha.TransformBlock(buf, 0, n, null, 0);
                        total += n;

                        if (!pjlSent && pjlReply != null && pjlReply.Length > 0 && total >= pjlReplyAfterBytes)
                        {
                            stream.Write(pjlReply, 0, pjlReply.Length);
                            stream.Flush();
                            pjlSent = true;
                            res.PjlSent = true;
                        }

                        if (throttleKBps > 0)
                        {
                            double expectedMs = (total / 1024.0) * 1000.0 / throttleKBps;
                            int sleepMs = (int)(expectedMs - drainSw.ElapsedMilliseconds);
                            if (sleepMs > 0)
                            {
                                if (sleepMs > 250) sleepMs = 250;
                                Thread.Sleep(sleepMs);
                            }
                        }
                    }
                    sha.TransformFinalBlock(new byte[0], 0, 0);
                    res.Sha256 = BytesToHex(sha.Hash);
                }

                drainSw.Stop();
                res.BytesReceived = total;
                res.DrainMs = drainSw.ElapsedMilliseconds;
                res.DrainKBps = drainSw.Elapsed.TotalSeconds > 0
                    ? Math.Round((total / 1024.0) / drainSw.Elapsed.TotalSeconds, 2)
                    : 0.0;
            }
            catch (OperationCanceledException)
            {
                res.Error = "Cancelled";
            }
            catch (Exception ex)
            {
                res.Error = ex.Message;
            }
            finally
            {
                totalSw.Stop();
                res.TotalMs = totalSw.ElapsedMilliseconds;
                if (client != null)
                {
                    try { client.Close(); } catch { }
                }
            }
            return res;
        });
    }

    public static Task<BenchSendResult> StartSendAsync(
        string bridgeIp,
        int bridgePort,
        byte[] payload,
        int chunkSize,
        int waitReplyMinBytes,
        int replyTimeoutMs,
        int releaseTimeoutMs)
    {
        return Task.Run(() =>
        {
            BenchSendResult res = new BenchSendResult();
            res.Sha256 = ComputeSha256Hex(payload);
            Stopwatch sw = Stopwatch.StartNew();
            using (TcpClient client = new TcpClient())
            {
                try
                {
                    client.NoDelay = true;
                    client.SendBufferSize = 65536;
                    client.ReceiveBufferSize = 16384;
                    client.SendTimeout = 30000;
                    client.ReceiveTimeout = releaseTimeoutMs;

                    IAsyncResult ar = client.BeginConnect(bridgeIp, bridgePort, null, null);
                    if (!ar.AsyncWaitHandle.WaitOne(5000))
                    {
                        res.Error = "TCP connect timeout to " + bridgeIp + ":" + bridgePort;
                        return res;
                    }
                    client.EndConnect(ar);
                    res.Connected = true;

                    NetworkStream stream = client.GetStream();
                    int off = 0;
                    int step = chunkSize > 0 ? chunkSize : 32768;
                    while (off < payload.Length)
                    {
                        int n = Math.Min(step, payload.Length - off);
                        stream.Write(payload, off, n);
                        off += n;
                    }
                    stream.Flush();
                    res.BytesSent = off;
                    res.SendMs = sw.ElapsedMilliseconds;
                    res.IngestKBps = sw.Elapsed.TotalSeconds > 0
                        ? Math.Round((off / 1024.0) / sw.Elapsed.TotalSeconds, 2)
                        : 0.0;

                    List<byte> reply = new List<byte>();
                    if (waitReplyMinBytes > 0)
                    {
                        byte[] rbuf = new byte[1024];
                        client.ReceiveTimeout = replyTimeoutMs;
                        Stopwatch rsw = Stopwatch.StartNew();
                        while (reply.Count < waitReplyMinBytes && rsw.ElapsedMilliseconds < replyTimeoutMs)
                        {
                            try
                            {
                                int rn = stream.Read(rbuf, 0, rbuf.Length);
                                if (rn <= 0) break;
                                for (int k = 0; k < rn; k++) reply.Add(rbuf[k]);
                            }
                            catch (IOException)
                            {
                                break;
                            }
                        }
                    }

                    client.Client.Shutdown(SocketShutdown.Send);

                    // Wait for ESP32 bridge to close PC socket (FIN) or drain remaining PJL reply.
                    byte[] drainBuf = new byte[1024];
                    client.ReceiveTimeout = releaseTimeoutMs;
                    try
                    {
                        while (true)
                        {
                            int rn = stream.Read(drainBuf, 0, drainBuf.Length);
                            if (rn <= 0) break;
                            for (int k = 0; k < rn; k++) reply.Add(drainBuf[k]);
                        }
                    }
                    catch (IOException ex)
                    {
                        res.Error = "No clean peer FIN: " + ex.Message;
                        return res;
                    }

                    res.ReleaseMs = sw.ElapsedMilliseconds;
                    res.ReplyBytes = reply.ToArray();
                    res.ReplyText = Encoding.ASCII.GetString(res.ReplyBytes);
                    res.Completed = true;
                }
                catch (Exception ex)
                {
                    res.Error = ex.Message;
                }
            }
            return res;
        });
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        try { _listener.Stop(); } catch { }
    }
}
