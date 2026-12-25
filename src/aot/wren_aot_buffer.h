#ifndef wren_aot_buffer_h
#define wren_aot_buffer_h

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// A growable text buffer for the tool's output.
typedef struct
{
  char* data;
  size_t length;
  size_t capacity;
} AotBuffer;

static inline void aotBufferPrintf(AotBuffer* buffer, const char* format, ...)
{
  for (;;)
  {
    size_t room = buffer->capacity - buffer->length;
    va_list args;
    va_start(args, format);
    int written = room > 0
                ? vsnprintf(buffer->data + buffer->length, room, format, args)
                : vsnprintf(NULL, 0, format, args);
    va_end(args);
    if (written < 0) return;

    if ((size_t)written < room)
    {
      buffer->length += (size_t)written;
      return;
    }

    size_t capacity = buffer->capacity == 0 ? 4096 : buffer->capacity * 2;
    while (capacity - buffer->length <= (size_t)written) capacity *= 2;
    buffer->data = (char*)realloc(buffer->data, capacity);
    buffer->capacity = capacity;
  }
}

static inline void aotBufferAppend(AotBuffer* buffer, const AotBuffer* other)
{
  if (other->length == 0) return;
  aotBufferPrintf(buffer, "%.*s", (int)other->length, other->data);
}

static inline void aotBufferFree(AotBuffer* buffer)
{
  free(buffer->data);
  buffer->data = NULL;
  buffer->length = buffer->capacity = 0;
}

#endif
