typedef struct { uint8_t *buf; size_t head, tail, cap; } ring_buf_t;
bool rb_push(ring_buf_t *rb, uint8_t d) {
    size_t n = (rb->head + 1) % rb->cap;
    if (n == rb->tail) return false;
    rb->buf[rb->head] = d; rb->head = n; return true;
}