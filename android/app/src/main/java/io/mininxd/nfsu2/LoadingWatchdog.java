package io.mininxd.nfsu2;

import android.content.Context;
import android.os.Process;
import android.os.SystemClock;
import android.util.AtomicFile;
import android.util.Log;

import io.mininxd.nfsu2.net.RoamNativeBridge;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Date;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;

final class LoadingWatchdog {
    static final String STALL_FILE = "loading-stall.txt";
    static final String CHECKPOINT_FILE = "last-loading-transition.txt";
    private static final String TAG = "NFSU2-LoadingWatch";
    private static final ScheduledExecutorService WORKER =
            Executors.newSingleThreadScheduledExecutor(task -> new Thread(task, TAG));

    private final Context context;
    private final State state = new State(SystemClock.uptimeMillis());
    private final ScheduledFuture<?> task;
    private boolean bridgeMissing;

    LoadingWatchdog(Context context) {
        this.context = context;
        task = WORKER.scheduleWithFixedDelay(this::poll, 1, 1, TimeUnit.SECONDS);
    }

    void close() {
        task.cancel(false);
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

        int previousFlow = state.flow;
        String stall = state.observe(SystemClock.uptimeMillis(), sample);
        if (previousFlow != state.flow && (isTransition(previousFlow) || isTransition(state.flow))) {
            save(CHECKPOINT_FILE, describe("Flow changed from " + previousFlow + " to " + state.flow, sample));
        }
        if (stall != null) {
            String report = describe(stall, sample);
            save(STALL_FILE, report);
            save(STALL_FILE, report + "\nRecent game log\n" + Diagnostics.logTail(240));
        }
    }

    private String describe(String event, long sample) {
        return new Date() + "\nGame process " + Process.myPid() + "\n" + event
                + "\nFrame callback count: " + (sample >>> 32)
                + "\nGuest game flow: " + state.flow
                + "\nCar loader busy: " + ((sample >>> 8) & 1)
                + "\nTrack streamer phase: " + ((sample >>> 16) & 255)
                + "\n\n" + Diagnostics.summary(context);
    }

    private void save(String name, String report) {
        AtomicFile file = new AtomicFile(new File(context.getFilesDir(), name));
        FileOutputStream stream = null;
        try {
            stream = file.startWrite();
            stream.write(report.getBytes(StandardCharsets.UTF_8));
            file.finishWrite(stream);
        } catch (IOException error) {
            file.failWrite(stream);
            Log.w(TAG, "Could not save " + name, error);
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
