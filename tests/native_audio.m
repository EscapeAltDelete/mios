#import "../native/audio.m"

int main(void) {
    AudioCapture capture = {0};
    capture.ready = dispatch_semaphore_create(0);
    publishAudio(&capture, 1);
    waitForAudio(&capture);

    // The producer sees the old tail, then the writer drains the last block.
    unsigned head = atomic_load_explicit(&capture.head, memory_order_relaxed);
    if (head == atomic_load_explicit(&capture.tail, memory_order_acquire)) return 1;
    atomic_store_explicit(&capture.tail, head, memory_order_release);
    publishAudio(&capture, head + 1);
    waitForAudio(&capture);
    if (atomic_load_explicit(&capture.head, memory_order_acquire) != head + 1) return 2;

    publishAudio(&capture, head + 2);
    publishAudio(&capture, head + 3);
    waitForAudio(&capture);
    if (atomic_load_explicit(&capture.head, memory_order_acquire) != head + 3 ||
        dispatch_semaphore_wait(capture.ready, DISPATCH_TIME_NOW) == 0) return 3;
    return 0;
}
