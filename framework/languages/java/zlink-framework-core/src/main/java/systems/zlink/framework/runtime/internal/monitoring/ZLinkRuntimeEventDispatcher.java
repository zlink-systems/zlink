package systems.zlink.framework.runtime.internal.monitoring;

import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

import systems.zlink.framework.monitoring.ZLinkFrameworkRuntimeStatus;
import systems.zlink.framework.runtime.diagnostics.ZLinkTelemetryOwner;

import java.util.Objects;

public final class ZLinkRuntimeEventDispatcher {
    private static final Logger LOGGER = LoggerFactory.getLogger("systems.zlink.framework.runtime");

    public void publishRuntimeTaskFailure(
            ZLinkTelemetryOwner.Host telemetryHost, String taskName, Throwable failure) {
        ZLinkTelemetryOwner.runtimeTaskFailure(
                telemetryHost, LOGGER, taskName, Objects.requireNonNull(failure, "failure"));
    }

    public void submitHostStatus(
            ZLinkTelemetryOwner.Host telemetryHost,
            ZLinkFrameworkRuntimeStatus status,
            String stage,
            Throwable failure) {
        if (LOGGER.isInfoEnabled()) {
            ZLinkTelemetryOwner.hostStatus(telemetryHost, this, status, stage, failure);
        }
    }

    public void publishHostStatus(ZLinkFrameworkRuntimeStatus status) {
        publishHostStatus(status, null, null);
    }

    public void publishHostStatus(
            ZLinkFrameworkRuntimeStatus status, String stage, Throwable failure) {
        Objects.requireNonNull(status, "status");
        var event =
                LOGGER.atInfo()
                        .addKeyValue("event", "zlink.runtime_status_changed")
                        .addKeyValue("state", status.state())
                        .addKeyValue("sequence", status.sequence());
        if (failure != null) {
            String message =
                    String.valueOf(failure.getMessage()).replace("\r", "\\r").replace("\n", "\\n");
            event.addKeyValue("stage", stage)
                    .addKeyValue("exception_type", failure.getClass().getName())
                    .addKeyValue("exception_message", message);
            Throwable cause = failure;
            while (cause.getCause() != null) {
                cause = cause.getCause();
            }
            String causeMessage =
                    String.valueOf(cause.getMessage()).replace("\r", "\\r").replace("\n", "\\n");
            event.addKeyValue("cause_type", cause.getClass().getName())
                    .addKeyValue("cause_message", causeMessage);
            var terminal = status.terminationResult().orElseThrow();
            event.addKeyValue("outcome", terminal.outcome())
                    .addKeyValue("reason", terminal.reason());
            event.log(
                    "ZLink runtime termination outcome={} reason={} stage={} exception_type={}"
                            + " exception_message={} cause_type={} cause_message={}",
                    terminal.outcome(),
                    terminal.reason(),
                    stage,
                    failure.getClass().getName(),
                    message,
                    cause.getClass().getName(),
                    causeMessage);
        } else {
            event.log("ZLink runtime status changed");
        }
    }
}
