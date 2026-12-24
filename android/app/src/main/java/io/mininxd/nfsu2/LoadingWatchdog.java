package io.mininxd.nfsu2;

import android.content.Context;
import android.os.Process;
import android.os.SystemClock;
import android.util.AtomicFile;
import android.util.Log;

import io.mininxd.nfsu2.net.RoamNativeBridge;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.Date;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;

final class LoadingWatchdog {
    static final String TRACE_FILE = "loading-events.txt";
    static final String PREVIOUS_TRACE_FILE = "loading-events-previous.txt";
    private static boolean traceStarted;
    private boolean traceUnavailable;
    private long lastTracePoll;
    private String lastSavedTrace;
    static final String STALL_FILE = "loading-stall.txt";
    static final String CHECKPOINT_FILE = "last-loading-transition.txt";
    static final String TIMELINE_FILE = "loading-timeline.txt";
    private static final long HISTORY_MS = 30_000;
    private static final long TIMELINE_WRITE_INTERVAL_MS = 5_000;
    private static final String TAG = "NFSU2-LoadingWatch";
    private static final ScheduledExecutorService WORKER =
            Executors.newSingleThreadScheduledExecutor(task -> new Thread(task, TAG));

    private final Context context;
    private final State state = new State(SystemClock.uptimeMillis());
    private final ScheduledFuture<?> task;
    private boolean bridgeMissing;
    private final ArrayDeque<Reading> history = new ArrayDeque<>();
    private long lastTimelineWrite;

    private static final class Reading {
        final long uptime;
        final long sample;

        Reading(long uptime, long sample) {
            this.uptime = uptime;
            this.sample = sample;
        }
    }

    LoadingWatchdog(Context context) {
        this.context = context;
        task = WORKER.scheduleWithFixedDelay(this::poll, 1, 1, TimeUnit.SECONDS);
    }

    void close() {
        task.cancel(false);
        // Serialize the final write with any poll already running.
        WORKER.execute(this::saveLoadingTrace);
    }

    private void poll() {
        if (bridgeMissing || !RoamNativeBridge.isLoaded()) return;
        final long sample;
        try {
            sample = RoamNativeBridge.nativeLoadingSample();
        } catch (UnsatisfiedLinkError missingBridge) {
            Log.w(TAG, "Loading diagnostics bridge is unavailable", missingBridge);
            bridgeMissing = true;
            return;
        }

        long now = SystemClock.uptimeMillis();
        long wallTime = System.currentTimeMillis();
        history.addLast(new Reading(now, sample));
        while (now - history.getFirst().uptime > HISTORY_MS) history.removeFirst();

        if (now - lastTracePoll >= 2_000) {
            lastTracePoll = now;
            saveLoadingTrace();
        }

        int previousFlow = state.flow;
        String stall = state.observe(now, sample);
        boolean changedTransition = previousFlow != state.flow
                && (isTransition(previousFlow) || isTransition(state.flow));
        if (changedTransition) {
            save(CHECKPOINT_FILE, describe("Flow changed from " + previousFlow + " to " + state.flow, sample));
        }
        if (changedTransition || stall != null
                || (isTransition(state.flow) && now - lastTimelineWrite >= TIMELINE_WRITE_INTERVAL_MS)) {
            save(TIMELINE_FILE, timeline(now, wallTime));
            lastTimelineWrite = now;
        }
        if (stall != null) {
            String report = describe(stall, sample) + "\n" + timeline(now, wallTime);
            save(STALL_FILE, report);
            report += "\nGuest loader memory\n" + RoamNativeBridge.nativeLoadingMemory();
            report += "\nProcess threads and kernel wait channels\n" + threadStates();
            save(STALL_FILE, report);
            save(STALL_FILE, report + "\nApp log requested for the preceding 30 seconds\n"
                    + Diagnostics.loadingLogSince(wallTime - HISTORY_MS));
        }
    }

    private void saveLoadingTrace() {
        if (!RoamNativeBridge.isLoaded()) return;
        if (traceUnavailable) return;
        String trace;
        try {
            trace = RoamNativeBridge.nativeLoadingTrace();
        } catch (UnsatisfiedLinkError missingBridge) {
            traceUnavailable = true;
            Log.w(TAG, "Loading event trace bridge is unavailable", missingBridge);
            return;
        }
        if (trace == null || trace.isEmpty() || trace.equals(lastSavedTrace)) return;
        if (!traceStarted) {
            File previous = new File(context.getFilesDir(), TRACE_FILE);
            if (previous.isFile()) {
                File backup = new File(context.getFilesDir(), PREVIOUS_TRACE_FILE);
                if (!previous.renameTo(backup)) {
                    Log.w(TAG, "Could not preserve the previous loading event trace");
                }
            }
            traceStarted = true;
        }
        if (save(TRACE_FILE, "Game process " + Process.myPid() + "\nSaved " + new Date() + "\n" + trace)) {
            lastSavedTrace = trace;
        }
    }

    private String timeline(long now, long wallTime) {
        StringBuilder output = new StringBuilder("Game process ").append(Process.myPid())
                .append("\nCaptured ").append(new Date(wallTime))
                .append("\nMilliseconds before capture | frame callback | game flow | car loader busy | track streamer phase\n");
        for (Reading reading : history) {
            long value = reading.sample;
            output.append(now - reading.uptime).append(" | ").append(value >>> 32)
                    .append(" | ").append(value == 0 ? "-" : String.valueOf(value & 255))
                    .append(" | ").append((value >>> 8) & 1)
                    .append(" | ").append((value >>> 16) & 255).append('\n');
        }
        return output.toString();
    }

    private static String threadStates() {
        File[] threads = new File("/proc/self/task").listFiles();
        if (threads == null) return "Thread list unavailable\n";
        StringBuilder output = new StringBuilder();
        int remaining = 128;
        for (File thread : threads) {
            if (remaining-- == 0) {
                output.append("Additional threads omitted\n");
                break;
            }
            output.append(thread.getName());
            try (BufferedReader status = new BufferedReader(new FileReader(new File(thread, "status")))) {
                for (String line; (line = status.readLine()) != null;) {
                    if (line.startsWith("Name:") || line.startsWith("State:")) output.append(' ').append(line);
                }
            } catch (IOException ignored) {
                output.append(" status unavailable");
            }
            try (BufferedReader wait = new BufferedReader(new FileReader(new File(thread, "wchan")))) {
                String channel = wait.readLine();
                output.append(" wait=").append(channel == null || "0".equals(channel) ? "unavailable" : channel);
            } catch (IOException ignored) {
                output.append(" wait=unavailable");
            }
            output.append('\n');
        }
        return output.toString();
    }

    private String describe(String event, long sample) {
        return new Date() + "\nGame process " + Process.myPid() + "\n" + event
                + "\nFrame callback count: " + (sample >>> 32)
                + "\nGuest game flow: " + state.flow
                + "\nCar loader busy: " + ((sample >>> 8) & 1)
                + "\nTrack streamer phase: " + ((sample >>> 16) & 255)
                + "\n\n" + Diagnostics.summary(context);
    }

    private boolean save(String name, String report) {
        AtomicFile file = new AtomicFile(new File(context.getFilesDir(), name));
        FileOutputStream stream = null;
        try {
            stream = file.startWrite();
            stream.write(report.getBytes(StandardCharsets.UTF_8));
            file.finishWrite(stream);
            return true;
        } catch (IOException error) {
            file.failWrite(stream);
            Log.w(TAG, "Could not save " + name, error);
            return false;
        }
    }

    private static boolean isTransition(int flow) {
        // Guest flow enters 2 while bringing up the front end, 4/5 when entering
        // a race or world, and 7/8 when leaving it. Front end and gameplay are 3/6.
        return flow == 2 || flow == 4 || flow == 5 || flow == 7 || flow == 8;
    }

    static final class State {
        static final long TIMEOUT_MS = 15_000;
        private long lastTick;
        private long lastFrameAt;
        private long transitionSince = -1;
        private boolean reportedNoFrames;
        private boolean reportedLoading;
        int flow = -1;

        State(long startedAt) {
            lastFrameAt = startedAt;
        }

        String observe(long now, long sample) {
            long tick = sample >>> 32;
            boolean hasNewFrame = tick != lastTick;
            if (hasNewFrame) {
                lastTick = tick;
                lastFrameAt = now;
                reportedNoFrames = false;
                flow = (int) (sample & 255);
                if (isTransition(flow)) {
                    if (transitionSince < 0) transitionSince = now;
                } else {
                    transitionSince = -1;
                    reportedLoading = false;
                }
            }

            long idle = now - lastFrameAt;
            if (idle >= TIMEOUT_MS) {
                if (reportedNoFrames) return null;
                reportedNoFrames = true;
                return "No new guest frame callback for " + idle / 1000 + " seconds";
            }
            long loading = transitionSince < 0 ? 0 : now - transitionSince;
            if (loading >= TIMEOUT_MS && !reportedLoading) {
                reportedLoading = true;
                return "Guest loading transition active for " + loading / 1000
                        + " seconds. Last frame callback " + idle / 1000 + " seconds ago";
            }
            return null;
        }
    }
}
