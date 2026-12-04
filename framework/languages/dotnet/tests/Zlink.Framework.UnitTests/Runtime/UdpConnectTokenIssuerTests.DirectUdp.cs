using System.Diagnostics;
using System.Globalization;
using System.Net;
using System.Net.Sockets;
using Xunit.Abstractions;
using Zlink.Framework.Runtime.Streams;

namespace Zlink.Framework.UnitTests;

public sealed partial class UdpConnectTokenIssuerTests(ITestOutputHelper output)
{
    private static readonly TimeSpan ProcessTimeout = TimeSpan.FromSeconds(10);

    [Fact]
    [Trait("native", "true")]
    public async Task direct_udp_single_client_accepts_dotnet_token_once_and_rejects_reuse()
    {
        var nativeDirectory = Environment.GetEnvironmentVariable("ZLINK_UDP_NATIVE_DIR");
        Assert.False(string.IsNullOrWhiteSpace(nativeDirectory),
            "Set ZLINK_UDP_NATIVE_DIR to the directory containing zlink_udp_server and udp_auth_probe.");
        var serverPath = Path.GetFullPath(Path.Combine(nativeDirectory, "zlink_udp_server"));
        var probePath = Path.GetFullPath(Path.Combine(nativeDirectory, "udp_auth_probe"));
        Assert.True(File.Exists(serverPath), $"Native UDP server is required at {serverPath}.");
        Assert.True(File.Exists(probePath), $"Native UDP auth probe is required at {probePath}.");
        _ = NativeReader.Value;

        var port = FindLoopbackPort();
        var directory = Directory.CreateTempSubdirectory("zlink-udp-issuer-");
        var logPath = Path.Combine(directory.FullName, "server.log");
        try
        {
            File.WriteAllText(logPath, string.Empty);
            // Preserve each trace line as it is emitted and keep the server as the tracked process.
            var start = new ProcessStartInfo("/bin/bash")
            {
                UseShellExecute = false,
                ArgumentList =
                {
                    "-c", "exec stdbuf -oL \"$@\" >> \"$0\" 2>&1", logPath,
                    serverPath, port, $"0x{Protocol:x}", Convert.ToHexString(Key),
                    "--bind-host", "127.0.0.1",
                },
            };
            start.Environment["ZLINK_UDP_AUTH_TRACE"] = "1";
            using var server = Process.Start(start) ?? throw new InvalidOperationException("Could not start the UDP server.");
            try
            {
                await WaitForServerLog(server, logPath, $"SERVER_OBJECT port={port} ");
                var token = ZLinkUdpConnectTokenIssuer.Issue(
                    new ZLinkUdpConnectTokenKeys(Key), Protocol, Client, $"127.0.0.1:{port}", [], Lifetime);
                var tokenPath = Path.Combine(directory.FullName, "connect.token");
                await File.WriteAllBytesAsync(tokenPath, token);

                await RunProbe(probePath, port, tokenPath, expectConnection: true);
                await WaitForServerLog(server, logPath, "server disconnected client ");
                await RunProbe(probePath, port, tokenPath, expectConnection: false);
                var log = await WaitForServerLog(server, logPath, "connect token has already been used");
                var accepted = Assert.Single(log.Split('\n'),
                    line => line.StartsWith("server accepted client ", StringComparison.Ordinal));
                Assert.Contains($" {Client:x16} in slot ", accepted, StringComparison.Ordinal);
            }
            finally
            {
                StopProcess(server);
            }
        }
        finally
        {
            if (File.Exists(logPath))
            {
                output.WriteLine(File.ReadAllText(logPath));
            }
            directory.Delete(recursive: true);
        }
    }

    private async Task RunProbe(string probePath, string port, string tokenPath, bool expectConnection)
    {
        var start = new ProcessStartInfo(probePath)
        {
            UseShellExecute = false,
            ArgumentList =
            {
                "127.0.0.1", port, $"0x{Protocol:x}", $"0x{Client:x}", tokenPath,
                expectConnection ? "1" : "0", "1500",
            },
        };
        using var probe = Process.Start(start) ?? throw new InvalidOperationException("Could not start the UDP auth probe.");
        using var timeout = new CancellationTokenSource(ProcessTimeout);
        try
        {
            await probe.WaitForExitAsync(timeout.Token);
            output.WriteLine($"udp_auth_probe expectConnection={expectConnection} exit={probe.ExitCode}");
            Assert.True(probe.ExitCode == 0,
                $"UDP auth probe exited with code {probe.ExitCode} (expectConnection={expectConnection}).");
        }
        catch (OperationCanceledException) when (timeout.IsCancellationRequested)
        {
            throw new TimeoutException($"UDP auth probe timed out (expectConnection={expectConnection}).");
        }
        finally
        {
            StopProcess(probe);
        }
    }

    private static async Task<string> WaitForServerLog(Process server, string path, string marker)
    {
        using var timeout = new CancellationTokenSource(ProcessTimeout);
        try
        {
            while (true)
            {
                Assert.False(server.HasExited, $"UDP server exited while waiting for '{marker}'.");
                var log = await File.ReadAllTextAsync(path, timeout.Token);
                if (log.Contains(marker, StringComparison.Ordinal))
                {
                    return log;
                }
                await Task.Delay(25, timeout.Token);
            }
        }
        catch (OperationCanceledException) when (timeout.IsCancellationRequested)
        {
            throw new TimeoutException($"UDP server did not log '{marker}' within {ProcessTimeout.TotalSeconds} seconds.");
        }
    }

    // Called from finally blocks: never throw here, so the original test failure stays visible.
    private static void StopProcess(Process process)
    {
        try
        {
            if (!process.HasExited)
            {
                process.Kill();
            }
        }
        catch (InvalidOperationException)
        {
            // The process exited between the check and Kill.
        }

        if (!process.WaitForExit((int)ProcessTimeout.TotalMilliseconds))
        {
            Console.Error.WriteLine($"UDP test process {process.Id} did not exit within {ProcessTimeout.TotalSeconds} seconds.");
        }
    }

    private static string FindLoopbackPort()
    {
        using var socket = new UdpClient(new IPEndPoint(IPAddress.Loopback, 0));
        return ((IPEndPoint)socket.Client.LocalEndPoint!).Port.ToString(CultureInfo.InvariantCulture);
    }
}
