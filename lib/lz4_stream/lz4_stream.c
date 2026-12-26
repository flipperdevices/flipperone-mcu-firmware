#include "lz4_stream.h"
#include <string.h>

#define LZ4_MATCH_MIN   (4)
#define LZ4_LENGTH_MORE (15) // in the token: more length bytes follow
#define LZ4_BYTE_MORE   (255) // in a length byte: another one follows

typedef enum {
    Lz4StreamStateToken,
    Lz4StreamStateLiteralLength,
    Lz4StreamStateLiterals,
    Lz4StreamStateOffsetLow, // the block may end here: its last sequence has no match
    Lz4StreamStateOffsetHigh,
    Lz4StreamStateMatchLength,
    Lz4StreamStateError,
} Lz4StreamState;

void lz4_stream_begin(Lz4Stream* instance, uint8_t* output, size_t size) {
    *instance = (Lz4Stream){.output = output, .size = size, .state = Lz4StreamStateToken};
}

static Lz4StreamState lz4_stream_match(Lz4Stream* instance) {
    if(instance->offset == 0 || instance->offset > instance->produced || instance->match > instance->size - instance->produced) {
        return Lz4StreamStateError;
    }
    uint8_t* to = instance->output + instance->produced;
    const uint8_t* from = to - instance->offset;
    if(instance->offset == 1) {
        memset(to, *from, instance->match);
    } else if(instance->offset >= instance->match) {
        memcpy(to, from, instance->match);
    } else {
        // Repeats what it has just written
        for(size_t i = 0; i < instance->match; i++) {
            to[i] = from[i];
        }
    }
    instance->produced += instance->match;
    return Lz4StreamStateToken;
}

static Lz4StreamState lz4_stream_step(Lz4Stream* instance, uint8_t byte) {
    switch(instance->state) {
    case Lz4StreamStateToken:
        instance->literals = byte >> 4;
        instance->match = (byte & 0x0F) + LZ4_MATCH_MIN;
        if(instance->literals == LZ4_LENGTH_MORE) {
            return Lz4StreamStateLiteralLength;
        }
        return instance->literals ? Lz4StreamStateLiterals : Lz4StreamStateOffsetLow;
    case Lz4StreamStateLiteralLength:
        instance->literals += byte;
        return byte == LZ4_BYTE_MORE ? Lz4StreamStateLiteralLength : Lz4StreamStateLiterals;
    case Lz4StreamStateOffsetLow:
        instance->offset = byte;
        return Lz4StreamStateOffsetHigh;
    case Lz4StreamStateOffsetHigh:
        instance->offset |= (uint16_t)byte << 8;
        if(instance->match == LZ4_LENGTH_MORE + LZ4_MATCH_MIN) {
            return Lz4StreamStateMatchLength;
        }
        return lz4_stream_match(instance);
    case Lz4StreamStateMatchLength:
        instance->match += byte;
        return byte == LZ4_BYTE_MORE ? Lz4StreamStateMatchLength : lz4_stream_match(instance);
    default:
        return Lz4StreamStateError;
    }
}

void lz4_stream_feed(Lz4Stream* instance, const uint8_t* data, size_t length) {
    while(length && instance->state != Lz4StreamStateError) {
        if(instance->state != Lz4StreamStateLiterals) {
            instance->state = lz4_stream_step(instance, *data);
            data++;
            length--;
            continue;
        }
        if(instance->literals > instance->size - instance->produced) {
            instance->state = Lz4StreamStateError;
            break;
        }
        const size_t count = length < instance->literals ? length : instance->literals;
        memcpy(instance->output + instance->produced, data, count);
        instance->produced += count;
        instance->literals -= count;
        data += count;
        length -= count;
        if(instance->literals == 0) {
            instance->state = Lz4StreamStateOffsetLow;
        }
    }
}

bool lz4_stream_is_complete(const Lz4Stream* instance) {
    return instance->state == Lz4StreamStateOffsetLow && instance->produced == instance->size;
}
