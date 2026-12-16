/*
 * Copyright (c) 2011 Apple Inc. All rights reserved.
 *
 * @APPLE_APACHE_LICENSE_HEADER_START@
 * 
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 * 
 *     http://www.apache.org/licenses/LICENSE-2.0
 * 
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 * 
 * @APPLE_APACHE_LICENSE_HEADER_END@
 */

/*
 * MODIFICATION NOTICE (Radio 305, Apache-2.0):
 * This file is modified from Apple's ALAC reference decoder. Bounds
 * checks were added for untrusted network packets: every read below is
 * bounded against bits->end (no read ever touches memory past the end),
 * and an overrun is latched as a sentinel (cur == end, bitIndex == 8)
 * with a zero return so callers can reject the packet. See
 * src/third_party/PROVENANCE.md.
 */

/*=============================================================================
    File:		ALACBitUtilities.c

	$NoKeywords: $
=============================================================================*/

#include <stdio.h>
#include "ALACBitUtilities.h"

// BitBufferInit
//
void BitBufferInit( BitBuffer * bits, uint8_t * buffer, uint32_t byteSize )
{
	bits->cur		= buffer;
	bits->end		= bits->cur + byteSize;
	bits->bitIndex	= 0;
	bits->byteSize	= byteSize;
}

// Radio 305 bounds helpers. The overrun sentinel is cur == end with
// bitIndex == 8: once latched, every read returns 0 without touching
// memory, and callers reject the packet. (cur == end with bitIndex == 0
// is not an overrun: the buffer was consumed exactly.)
static uint32_t BitBufferBitsRemaining( const BitBuffer * bits )
{
	uint64_t	remainingBytes;

	if ( bits->cur >= bits->end )
		return 0;
	if ( bits->bitIndex >= 8 )
		return 0;

	remainingBytes = (uint64_t)(bits->end - bits->cur);
	if ( remainingBytes > 0xFFFFFFFFu / 8u )
		return 0xFFFFFFFFu;

	return (uint32_t)(remainingBytes * 8u - bits->bitIndex);
}

static void BitBufferSetOverrun( BitBuffer * bits )
{
	bits->cur		= bits->end;
	bits->bitIndex	= 8;
}

static uint8_t BitBufferByteAt( const BitBuffer * bits, uint32_t offset )
{
	if ( bits->cur + offset < bits->end )
		return bits->cur[offset];
	return 0;
}

// BitBufferRead
//
uint32_t BitBufferRead( BitBuffer * bits, uint8_t numBits )
{
	uint32_t		returnBits = 0;
	uint32_t		bitIndex;
	uint32_t		byteOffset = 0;
	uint32_t		bitsLeft;

	if ( numBits == 0 )
		return 0;

	if ( (numBits > 32) || ((uint32_t)numBits > BitBufferBitsRemaining( bits )) )
	{
		BitBufferSetOverrun( bits );
		return 0;
	}

	// Extract bit by bitfield so the only bytes touched are the ones
	// holding the requested bits, all within [cur, end).
	bitIndex	= bits->bitIndex;
	bitsLeft	= numBits;
	while ( bitsLeft > 0 )
	{
		uint32_t	take	= 8 - bitIndex;
		uint32_t	shift;
		uint32_t	mask;
		uint8_t		byte;

		if ( take > bitsLeft )
			take = bitsLeft;

		byte	= BitBufferByteAt( bits, byteOffset );
		shift	= 8 - bitIndex - take;
		mask	= (take >= 8) ? 0xFFu : ((1u << take) - 1);

		returnBits = (returnBits << take) | (((uint32_t)byte >> shift) & mask);

		bitsLeft	-= take;
		bitIndex	+= take;
		if ( bitIndex == 8 )
		{
			bitIndex = 0;
			byteOffset++;
		}
	}

	bits->cur		+= byteOffset;
	bits->bitIndex	= bitIndex;

	return returnBits;
}

// BitBufferReadSmall
//
// Reads up to 8 bits
uint8_t BitBufferReadSmall( BitBuffer * bits, uint8_t numBits )
{
	//Assert( numBits <= 8 );
	return (uint8_t) BitBufferRead( bits, numBits );
}

// BitBufferReadOne
//
// Reads one byte
uint8_t BitBufferReadOne( BitBuffer * bits )
{
	return (uint8_t) BitBufferRead( bits, 1 );
}

// BitBufferPeek
//
uint32_t BitBufferPeek( BitBuffer * bits, uint8_t numBits )
{
	BitBuffer	peeked = *bits;
	uint32_t	returnBits;

	returnBits = BitBufferRead( &peeked, numBits );

	// Only latch the overrun sentinel into the caller's buffer; a
	// successful peek leaves the read position untouched.
	if ( peeked.bitIndex >= 8 )
		*bits = peeked;

	return returnBits;
}

// BitBufferPeekOne
//
uint32_t BitBufferPeekOne( BitBuffer * bits )
{
	return BitBufferPeek( bits, 1 );
}

// BitBufferUnpackBERSize
//
uint32_t BitBufferUnpackBERSize( BitBuffer * bits )
{
	uint32_t		size;
	uint8_t		tmp;
	
	for ( size = 0, tmp = 0x80u; tmp &= 0x80u; size = (size << 7u) | (tmp & 0x7fu) )
		tmp = (uint8_t) BitBufferReadSmall( bits, 8 );
	
	return size;
}

// BitBufferGetPosition
//
uint32_t BitBufferGetPosition( BitBuffer * bits )
{
	uint8_t *		begin;
	
	begin = bits->end - bits->byteSize;
	
	return ((uint32_t)(bits->cur - begin) * 8) + bits->bitIndex;
}

// BitBufferByteAlign
//
void BitBufferByteAlign( BitBuffer * bits, int32_t addZeros )
{
	// align bit buffer to next byte boundary, writing zeros if requested
	if ( bits->bitIndex == 0 || bits->bitIndex >= 8 )
		return;

	if ( addZeros )
		BitBufferWrite( bits, 0, 8 - bits->bitIndex );
	else	
		BitBufferAdvance( bits, 8 - bits->bitIndex );	
}

// BitBufferAdvance
//
void BitBufferAdvance( BitBuffer * bits, uint32_t numBits )
{
	if ( numBits == 0 )
		return;

	if ( bits->bitIndex >= 8 )
		return;	// overrun already latched

	if ( numBits > BitBufferBitsRemaining( bits ) )
	{
		BitBufferSetOverrun( bits );
		return;
	}

	bits->bitIndex += numBits;
	bits->cur += (bits->bitIndex >> 3);
	bits->bitIndex &= 7;
}

// BitBufferRewind
//
void BitBufferRewind( BitBuffer * bits, uint32_t numBits )
{
	uint32_t	numBytes;
	
	if ( numBits == 0 )
		return;
	
	if ( bits->bitIndex >= numBits )
	{
		bits->bitIndex -= numBits;
		return;
	}
	
	numBits -= bits->bitIndex;
	bits->bitIndex = 0;

	numBytes	= numBits / 8;
	numBits		= numBits % 8;
	
	bits->cur -= numBytes;
	
	if ( numBits > 0 )
	{
		bits->bitIndex = 8 - numBits;
		bits->cur--;
	}
	
	if ( bits->cur < (bits->end - bits->byteSize) )
	{
		//DebugCMsg("BitBufferRewind: Rewound too far.");

		bits->cur		= (bits->end - bits->byteSize);
		bits->bitIndex	= 0;
	}
}

// BitBufferWrite
//
void BitBufferWrite( BitBuffer * bits, uint32_t bitValues, uint32_t numBits )
{
	uint32_t				invBitIndex;
	
	RequireAction( bits != nil, return; );
	RequireActionSilent( numBits > 0, return; );

	invBitIndex = 8 - bits->bitIndex;

	while ( numBits > 0 )
	{
		uint32_t		tmp;
		uint8_t		shift;
		uint8_t		mask;
		uint32_t		curNum;

		curNum = MIN( invBitIndex, numBits );

		tmp = bitValues >> (numBits - curNum);

		shift  = (uint8_t)(invBitIndex - curNum);
		mask   = 0xffu >> (8 - curNum);		// must be done in two steps to avoid compiler sequencing ambiguity
		mask <<= shift;

		bits->cur[0] = (bits->cur[0] & ~mask) | (((uint8_t) tmp << shift)  & mask);
		numBits -= curNum;

		// increment to next byte if need be
		invBitIndex -= curNum;
		if ( invBitIndex == 0 )
		{
			invBitIndex = 8;
			bits->cur++;
		}
	}

	bits->bitIndex = 8 - invBitIndex;
}

void	BitBufferReset( BitBuffer * bits )
//void BitBufferInit( BitBuffer * bits, uint8_t * buffer, uint32_t byteSize )
{
	bits->cur		= bits->end - bits->byteSize;
    bits->bitIndex	= 0;
}

#if PRAGMA_MARK
#pragma mark -
#endif
