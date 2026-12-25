#include "mp3_buffer.h"
#include "freertos/ringbuf.h"
#include <string.h>
// 缓冲区不是让网络恢复传输，而是在网络暂时停止传输时，仍然给后面的解码器和播放任务提供数据
static RingbufHandle_t mp3_ring = NULL;

bool mp3_buffer_init()
{
    mp3_ring = xRingbufferCreateNoSplit(
        sizeof(Mp3Block), MP3_RING_BLOCKS);
    return mp3_ring != NULL;
}

bool mp3_send_block(const Mp3Block &block, TickType_t wait)
{
    return xRingbufferSend(mp3_ring, &block,
                           sizeof(block), wait) == pdTRUE;
}

bool mp3_receive_block(Mp3Block &block, TickType_t wait)
{
    size_t size = 0;
    void *item = xRingbufferReceive(mp3_ring, &size, wait);
    if (!item)
        return false;
    bool ok = size == sizeof(Mp3Block);
    if (ok)
        memcpy(&block, item, sizeof(block));
    vRingbufferReturnItem(mp3_ring, item);
    return ok;
}

UBaseType_t mp3_waiting_blocks()
{
    UBaseType_t count = 0;
    vRingbufferGetInfo(mp3_ring, NULL, NULL, NULL, NULL, &count);
    return count;
}