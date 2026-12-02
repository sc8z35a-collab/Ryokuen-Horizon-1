package com.ryokuen.horizon.security;

import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Bounded per-slot coalescing, distinct-slot FIFO single-thread asynchronous save worker eliminating
 * UI-thread fsync() ANR blocking while preserving strict monotonic .gen/.gen.bak ordering and bounded RAM (Q118:A, Q120:A, Q133:A).
 */
public final class AsyncSaveDispatcher {

    public static final int MAX_PENDING_SLOTS = 16;

    @FunctionalInterface
    public interface SaveSink {
        boolean persist(String slotName, byte[] payload);
    }

    private static final class PendingSave {
        final String slotName;
        final byte[] payload;
        final SaveSink sink;

        PendingSave(String slotName, byte[] payload, SaveSink sink) {
            this.slotName = slotName;
            this.payload = payload;
            this.sink = sink;
        }
    }

    private final Object queueLock = new Object();
    private final LinkedHashMap<String, PendingSave> pendingBySlot = new LinkedHashMap<>();
    private final Thread workerThread;
    private boolean shutdownRequested = false;

    private final AtomicBoolean lastSaveFailed = new AtomicBoolean(false);
    private final AtomicLong completedSaves = new AtomicLong(0L);
    private final AtomicLong failedSaves = new AtomicLong(0L);
    private final AtomicLong coalescedSaves = new AtomicLong(0L);

    public AsyncSaveDispatcher() {
        this.workerThread = new Thread(this::workerLoop, "RyokuenSaveWorker");
        this.workerThread.setDaemon(false);
        this.workerThread.setPriority(Thread.NORM_PRIORITY);
        this.workerThread.start();
    }

    private void workerLoop() {
        while (true) {
            PendingSave nextTask;
            synchronized (queueLock) {
                while (pendingBySlot.isEmpty() && !shutdownRequested) {
                    try {
                        queueLock.wait();
                    } catch (InterruptedException ignored) {
                        // Re-check queue & shutdown flag so pending snapshots flush cleanly
                    }
                }
                if (pendingBySlot.isEmpty()) {
                    return;
                }
                Iterator<Map.Entry<String, PendingSave>> it = pendingBySlot.entrySet().iterator();
                Map.Entry<String, PendingSave> head = it.next();
                nextTask = head.getValue();
                it.remove();
            }

            boolean ok = false;
            try {
                ok = nextTask.sink.persist(nextTask.slotName, nextTask.payload);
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
        }
    }

    /**
     * Defensively clones the serialized payload on the caller thread and schedules bounded per-slot coalesced FIFO persistence.
     * - Same-slot pending snapshots are replaced in-place so the newest payload always persists without unbounded heap growth.
     * - Distinct slots execute in strict FIFO order; exceeding MAX_PENDING_SLOTS distinct queued slots fails closed.
     * - Returns false immediately if arguments are invalid or the dispatcher has already initiated shutdown.
     */
    public boolean enqueueSave(String slotName, byte[] payload, SaveSink sink) {
        if (slotName == null || slotName.isEmpty() || payload == null || payload.length == 0 || sink == null) {
            lastSaveFailed.set(true);
            failedSaves.incrementAndGet();
            return false;
        }
        final byte[] immutableCopy = payload.clone();
        synchronized (queueLock) {
            if (shutdownRequested) {
                return false;
            }
            if (pendingBySlot.containsKey(slotName)) {
                pendingBySlot.put(slotName, new PendingSave(slotName, immutableCopy, sink));
                coalescedSaves.incrementAndGet();
            } else {
                if (pendingBySlot.size() >= MAX_PENDING_SLOTS) {
                    lastSaveFailed.set(true);
                    failedSaves.incrementAndGet();
                    return false;
                }
                pendingBySlot.put(slotName, new PendingSave(slotName, immutableCopy, sink));
            }
            queueLock.notifyAll();
            return true;
        }
    }

    /**
     * Initiates orderly shutdown and waits up to timeoutMillis for all pending queued saves to flush safely.
     * Restores the thread interrupt status if interrupted while awaiting completion.
     */
    public boolean flushAndShutdown(long timeoutMillis) {
        synchronized (queueLock) {
            shutdownRequested = true;
            queueLock.notifyAll();
        }
        final long waitMs = Math.max(timeoutMillis, 1L);
        try {
            workerThread.join(waitMs);
            return !workerThread.isAlive();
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

    public long getCoalescedSaveCount() {
        return coalescedSaves.get();
    }
}
