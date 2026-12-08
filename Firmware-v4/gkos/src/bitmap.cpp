#include "etnaviv_drv.h"
#include "etnaviv_gpu.h"
#include "etnaviv_cmdbuf.h"
#include "bitmap.h"


/* bits is number of bits in the bitmap
    order is log2 of number of bits
*/

int bitmap_find_free_region(uint64_t * bitmap,
 	int bits,
 	int order)
{
    auto nbits = 1UL << order;
    auto trials = bits / nbits;
    if(nbits > 64)
    {
        klog("bitmap_find_free_region not implemented for order %d\n", order);
        return -EINVAL;
    }
    auto tests_per_word = 64 / nbits;
    auto test = (1UL << nbits) - 1;
    for(auto i = 0ul, shift = 0ul; i < trials; )
    {
        shift &= 63;
        auto ctest = test << shift;
        auto cword = i / tests_per_word;

        if(bitmap[cword] == ~0UL)
        {
            // full word
            i += tests_per_word;
            continue;
        }

        if((bitmap[cword] & ctest) == 0)
        {
            // found a free range
#if GPU_DEBUG > 4
            klog("bitmap_find_free_region: order=%d, alloc %lu bits at position %lu (cword=%lu, total bits=%d)\n",
                order, nbits, i * nbits, cword, bits);
#endif
                bitmap[cword] |= ctest;
            return i * nbits;
        }

        i++;
        shift += nbits;
    }

    klog("bitmap: find_free_region failed\n");

    return -ENOMEM;
}

void bitmap_zero(uint64_t *bmp, int bits)
{
    for(auto i = 0; i < bits/64; i++)
        bmp[i] = 0;
}

void bitmap_set (unsigned long *bitmap, unsigned int start, unsigned int nbits)
{
    // HIGHLY unoptimised.
    // TODO
    /* Essentially linux creates a uint64_t first_word variable and last_word
        variable to set the non-complete words at the beginning/end of the
        range, and then sets all words in between to ~0

        Because this is mostly used in run-once init code it hasn't been
        optimised for gkos yet.
    */
    while(nbits--)
    {
        set_bit(start++, bitmap);
    }
}

void set_bit(long nr, volatile unsigned long *addr)
{
    volatile uint64_t *bmp = (volatile uint64_t *)addr;
    auto word_addr = nr / (sizeof(*bmp) * 8);
    auto bit_addr = nr % (sizeof(*bmp) * 8);
    bmp[word_addr] = bmp[word_addr] | (1UL << bit_addr);
}

void clear_bit(long nr, volatile unsigned long *addr)
{
    volatile uint64_t *bmp = (volatile uint64_t *)addr;
    auto word_addr = nr / (sizeof(*bmp) * 8);
    auto bit_addr = nr % (sizeof(*bmp) * 8);
    bmp[word_addr] = bmp[word_addr] & ~(1UL << bit_addr);
}

bool test_bit(long nr, volatile unsigned long *addr)
{
    volatile uint64_t *bmp = (volatile uint64_t *)addr;
    auto word_addr = nr / (sizeof(*bmp) * 8);
    auto bit_addr = nr % (sizeof(*bmp) * 8);
    return (bmp[word_addr] & (1UL << bit_addr)) != 0;
}

unsigned int find_next_bit(const unsigned long *addr, unsigned int nbits, unsigned int from)
{
    auto bmp = (uint64_t *)addr;
    auto start_word = from / (sizeof(*bmp) * 8);
    auto start_bit = from % (sizeof(*bmp) * 8);
    auto start_mask = (~0ULL) << start_bit;
    auto nwords = ALIGN(nbits, sizeof(*bmp) * 8) / (sizeof(*bmp) * 8);

    for(auto cword = start_word; cword < nwords; cword++)
    {
        auto cmask = (cword == start_word) ? start_mask : ~0ULL;
        auto cval = bmp[cword] & cmask;

        if(cval == 0)
        {
            continue;
        }

        return cword * (sizeof(*bmp) * 8) + __builtin_ctz(cval);
    }

    return nbits;
}

unsigned long find_first_zero_bit(const unsigned long *addr,
					 unsigned long nbits)
{
    auto bmp = (uint64_t *)addr;
    auto nwords = ALIGN(nbits, sizeof(*bmp) * 8) / (sizeof(*bmp) * 8);
    for(auto cword = 0ull; cword < nwords; cword++)
    {
        auto cval = bmp[cword];
        if(cval == ~0ULL)
            continue;

        return cword * (sizeof(*bmp) * 8) + __builtin_ctz(~cval);
    }
    return nbits;
}

void bitmap_release_region (unsigned long * bitmap,
 	int pos,
 	int order)
{
    auto nbits = 1UL << order;
    if(nbits > 64)
    {
        klog("bitmap_release_region not implemented for order %d\n", order);
        return;
    }

#if GPU_DEBUG > 4
    klog("bitmap_release_region: %u bits at pos %u\n", nbits, pos);
#endif

    auto set_bits = (1UL << nbits) - 1;

    auto cword = pos / 64U;
    auto cbit = pos % 64U;
    auto cbits = set_bits << cbit;

    auto &word = bitmap[cword];
    word &= ~cbits;
}

/* In class form */
#define BIT_TO_LONG(x)  ((x) / 64U)
#define BIT_TO_LONGSIZE(x) (((x) + 63U) / 64U)

void BitmapBase::SetBit(size_t nr)
{
    if(nr >= nbits)
        return;
    auto word_addr = nr / (sizeof(*bmp) * 8);
    auto bit_addr = nr % (sizeof(*bmp) * 8);
    bmp[word_addr] = bmp[word_addr] | (1UL << bit_addr);
}

void BitmapBase::ClearBit(size_t nr)
{
    if(nr >= nbits)
        return;
    auto word_addr = nr / (sizeof(*bmp) * 8);
    auto bit_addr = nr % (sizeof(*bmp) * 8);
    bmp[word_addr] = bmp[word_addr] & ~(1UL << bit_addr);
}

bool BitmapBase::TestBit(size_t nr) const
{
    if(nr >= nbits)
        return false;
    auto word_addr = nr / (sizeof(*bmp) * 8);
    auto bit_addr = nr % (sizeof(*bmp) * 8);
    return (bmp[word_addr] & (1UL << bit_addr)) != 0;
}

ssize_t BitmapBase::FindFirstUnset() const
{
    for(auto cword = 0ull; cword < nlongs; cword++)
    {
        auto cval = bmp[cword];
        if(cval == ~0ULL)
            continue;

        auto ret = cword * (sizeof(*bmp) * 8) + __builtin_ctzll(~cval);
        if(ret >= nbits)
            return -1;
        else
            return (ssize_t)ret;
    }
    return -1;
}

ssize_t BitmapBase::FindFirstSet() const
{
    for(auto cword = 0ull; cword < nlongs; cword++)
    {
        auto cval = bmp[cword];
        if(cval == 0ULL)
            continue;

        auto ret = cword * (sizeof(*bmp) * 8) + __builtin_ctzll(cval);
        if(ret >= nbits)
            return -1;
        else
            return (ssize_t)ret;
    }
    return -1;
}

void BitmapBase::Zero()
{
    if(!bmp)
        return;
    
    for(auto i = 0u; i < nlongs; i++)
        bmp[i] = 0;
}
