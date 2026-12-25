#include "pcm_buffer.h"
#include "freertos/ringbuf.h"
#include <string.h>

static RingbufHandle_t pcm_ring = NULL;

bool pcm_buffer_init()
{
    pcm_ring = xRingbufferCreateNoSplit(
        sizeof(PcmBlock), PCM_RING_BLOCKS);

    return pcm_ring != NULL;
}
// 网络音频数据解码后，存入PCM Ring Buffer，然后由 play_task 驱动 I2S DMA 将数据搬运到功放芯片
bool pcm_send_block(const PcmBlock &block, TickType_t wait)
{
    // Send 将结构体内容复制到 Ring Buffer。
    return xRingbufferSend(pcm_ring, &block,
                           sizeof(block), wait) == pdTRUE;
}

bool pcm_receive_block(PcmBlock &block, TickType_t wait)
{
    size_t size = 0;
    void *item = xRingbufferReceive(pcm_ring, &size, wait);
    if (item == NULL)
        return false;

    bool ok = size == sizeof(PcmBlock);
    if (ok)
        memcpy(&block, item, sizeof(block));

    // Receive 返回的是缓冲区内部地址，必须归还。
    // 这里复制到调用者的局部数组后就释放，避免持有期间占用空间。
    vRingbufferReturnItem(pcm_ring, item);
    return ok;
}

UBaseType_t pcm_waiting_blocks()
{
    UBaseType_t count = 0;
    vRingbufferGetInfo(pcm_ring, NULL, NULL, NULL, NULL, &count);
    return count;
}