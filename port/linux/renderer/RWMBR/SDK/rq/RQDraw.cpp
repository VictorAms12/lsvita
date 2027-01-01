#include "RenderQueue.h"
#include "RQShader.h"

void RQDrawIndexed(RQShader *withShader, RQDrawMode mode, unsigned int count, void *indexOffset)
{
    withShader->Select();
    renderQueue->QueueCommand(rqDrawIndexed);
    {
        const unsigned int send = mode;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const unsigned int send = count;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const void *send = indexOffset;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
#if defined(PLATFORM_VITA)
    renderQueue->PublishQueued(); /* §62: batch publish at each draw */
#endif
}

void RQDrawNonIndexed(RQShader *withShader, RQDrawMode mode, unsigned int offset, unsigned int count)
{
    withShader->Select();
    renderQueue->QueueCommand(rqDrawNonIndexed);
    {
        const unsigned int send = mode;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const unsigned int send = offset;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const unsigned int send = count;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
#if defined(PLATFORM_VITA)
    renderQueue->PublishQueued(); /* §62: batch publish at each draw */
#endif
}
