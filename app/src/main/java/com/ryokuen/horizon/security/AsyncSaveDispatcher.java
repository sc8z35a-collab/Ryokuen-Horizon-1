package com.ryokuen.horizon.security;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Single-thread FIFO asynchronous save worker eliminating UI-thread fsync() ANR blocking during
 * Activity.onPause() / verdict commits while preserving strict monotonic .gen/.gen.bak ordering (Q118:A, Q120:A).
 */
public final class AsyncSaveDispatcher {

    @FunctionalInterface
    public interface SaveSink {
        boolean persist(String slotName, byte[] payload);
    }

    private final ExecutorService executor;
    private final AtomicBoolean shutdownRequested = new AtomicBoolean(false);
    private final AtomicBoolean lastSaveFailed = new AtomicBoolean(false);
    private final AtomicLong completedSaves = new AtomicLong(0L);
    private final AtomicLong failedSaves = new AtomicLong(0L);

    public AsyncSaveDispatcher() {
        this.executor = Executors.newSingleThreadExecutor(r -> {
            Thread t = new Thread(r, "RyokuenSaveWorker");
            t.setDaemon(false);
            t.setPriority(Thread.NORM_PRIORITY);
            return t;
        });
    }

    /**
     * Defensively clones the serialized payload on the caller thread and schedules strictly ordered FIFO persistence.
     * Returns false immediately if arguments are invalid or the dispatcher has already initiated shutdown.
     */
    public boolean enqueueSave(String slotName, byte[] payload, SaveSink sink) {
        if (slotName == null || slotName.isEmpty() || payload == null || payload.length == 0 || sink == null) {
            lastSaveFailed.set(true);
            failedSaves.incrementAndGet();
            return false;
        }
        if (shutdownRequested.get()) {
            return false;
        }
        final byte[] immutableCopy = payload.clone();
        try {
            executor.execute(() -> {
                boolean ok = false;
                try {
                    ok = sink.persist(slotName, immutableCopy);
                } catch (RuntimeException ignored) {
                    ok = false;
                }
                if (ok) {
                    completedSaves.incrementAndGet();
                    lastSaveFailed.set(false);
                } else {
                    failedSaves.incrementAndGet();
                    lastSaveFailed.set(true);
                }
            });
            return true;
        } catch (RejectedExecutionException ignored) {
            failedSaves.incrementAndGet();
            lastSaveFailed.set(true);
            return false;
        }
    }

    /**
     * Initiates orderly shutdown and waits up to timeoutMillis for all pending FIFO saves to flush safely.
     * Restores the thread interrupt status if interrupted while awaiting completion.
     */
    public boolean flushAndShutdown(long timeoutMillis) {
        shutdownRequested.set(true);
        executor.shutdown();
        final long waitMs = Math.max(timeoutMillis, 1L);
        try {
            return executor.awaitTermination(waitMs, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    public boolean hasLastSaveFailed() {
        return lastSaveFailed.get();
    }

    public long getCompletedSaveCount() {
        return completedSaves.get();
    }

    public long getFailedSaveCount() {
        return failedSaves.get();
    }
}
