#ifndef BITMAP_H
#define BITMAP_H

#include <cstdlib>
#include <cstddef>
#include <sys/types.h>
#include <memory>

/* Simple bitmap class with both static and dynamic alloc */
class BitmapBase
{
    protected:
        uint64_t *bmp = nullptr;
        size_t nlongs = 0;
        size_t nbits = 0;

    public:
        void Zero();
        void SetBit(size_t idx);
        void ClearBit(size_t idx);
        ssize_t FindFirstSet() const;
        ssize_t FindFirstUnset() const;
        bool TestBit(size_t idx) const;
};

#define BIT_TO_LONGSIZE(x) (((x) + 63U) / 64U)

template <int n = 0> class Bitmap : public BitmapBase
{
    protected:
        ulong _b[BIT_TO_LONGSIZE(n)] = { 0 };

    public:
        Bitmap(size_t nbits);
        Bitmap()
        {
            bmp = _b;
            nbits = n;
            nlongs = BIT_TO_LONGSIZE(n);
        };
        void SetSize(size_t nbits);
};

template <> class Bitmap<0> : public BitmapBase
{
    protected:
        std::shared_ptr<uint64_t[]> _b = nullptr;

    public:
        Bitmap() = default;

        void SetSize(size_t n)
        {
            nlongs = BIT_TO_LONGSIZE(n);
            nbits = n;
            _b = std::make_shared<uint64_t[]>(nlongs);
            bmp = _b.get();
            Zero();
        }

        Bitmap(size_t bitcount)
        {
            SetSize(bitcount);
        }
};

Bitmap(size_t) -> Bitmap<0>;

#endif
