using Microsoft.Extensions.DependencyInjection;
using Microsoft.Extensions.Logging;
using Zlink.Framework.AspNetCore;

namespace Zlink.Framework.UnitTests;

public sealed class FrameworkDiagnosticLogTests
{
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task Runtime_diagnostic_does_not_block_the_reporting_path(bool timer)
    {
        var logger = new BlockingDiagnosticLogger<ZLinkFrameworkRuntime>(
            timer ? "Spot timer handler failed." : "handoff-test"
        );
        var services = new ServiceCollection();
        services.AddZLinkFramework(options => options.DisableImplicitHandlerAutoRegistration());
        services.AddLogging(builder => builder.AddProvider(logger));
        await using var provider = services.BuildServiceProvider();
        var runtime = provider.GetRequiredService<ZLinkFrameworkRuntime>();
        var failure = new InvalidOperationException("timer failure");
        var operation = Task.Run(() =>
        {
            if (timer)
                runtime.ReportTimerFailure(
                    "source",
                    "spot",
                    false,
                    "timer",
                    GetType(),
                    default,
                    failure,
                    true
                );
            else
                runtime.LogActorHandoff("handoff-test");
        });

        var log = await logger.AssertDeliveredWhileCompletingAsync(operation);
        Assert.Equal(timer ? LogLevel.Error : LogLevel.Information, log.Level);
        Assert.Equal(
            timer ? "Zlink.Framework.SpotTimer" : "Zlink.Framework.ActorHandoff",
            log.Category
        );
        Assert.Same(timer ? failure : null, log.Error);
        Assert.Contains(
            timer ? "timer=timer" : "handoff-test",
            log.Message,
            StringComparison.Ordinal
        );
    }
}

internal sealed class BlockingDiagnosticLogger<T>(string prefix) : ILogger<T>, ILoggerProvider
{
    private static readonly TimeSpan Timeout = TimeSpan.FromSeconds(10);
    private readonly TaskCompletionSource<LogRecord> _entered = new(
        TaskCreationOptions.RunContinuationsAsynchronously
    );
    private readonly TaskCompletionSource _release = new(
        TaskCreationOptions.RunContinuationsAsynchronously
    );

    internal sealed record LogRecord(
        LogLevel Level,
        EventId EventId,
        string? Category,
        string Message,
        Exception? Error,
        string? Thread
    );

    internal async Task<LogRecord> AssertDeliveredWhileCompletingAsync(Task operation)
    {
        try
        {
            var record = await _entered.Task.WaitAsync(Timeout);
            Assert.Equal("ZLink message-flow delivery", record.Thread);
            await operation.WaitAsync(Timeout);
            return record;
        }
        finally
        {
            _release.TrySetResult();
            await operation.WaitAsync(Timeout);
        }
    }

    public ILogger CreateLogger(string categoryName) => new CategoryLogger(this, categoryName);

    public void Dispose() => _release.TrySetResult();

    public IDisposable? BeginScope<TState>(TState state)
        where TState : notnull => null;

    public bool IsEnabled(LogLevel logLevel) => true;

    public void Log<TState>(
        LogLevel logLevel,
        EventId eventId,
        TState state,
        Exception? exception,
        Func<TState, Exception?, string> formatter
    ) => Record(logLevel, eventId, null, formatter(state, exception), exception);

    private void Record(
        LogLevel level,
        EventId eventId,
        string? category,
        string message,
        Exception? error
    )
    {
        if (message.StartsWith(prefix, StringComparison.Ordinal))
        {
            _entered.TrySetResult(
                new(level, eventId, category, message, error, Thread.CurrentThread.Name)
            );
            _release.Task.GetAwaiter().GetResult();
        }
    }

    private sealed class CategoryLogger(BlockingDiagnosticLogger<T> owner, string category)
        : ILogger
    {
        public IDisposable? BeginScope<TState>(TState state)
            where TState : notnull => null;

        public bool IsEnabled(LogLevel logLevel) => owner.IsEnabled(logLevel);

        public void Log<TState>(
            LogLevel logLevel,
            EventId eventId,
            TState state,
            Exception? exception,
            Func<TState, Exception?, string> formatter
        ) => owner.Record(logLevel, eventId, category, formatter(state, exception), exception);
    }
}
