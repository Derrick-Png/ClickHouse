#pragma once

#include <base/types.h>

#include <bit>
#include <cstddef>
#include <iterator>
#include <utility>


/// Go's sorting algorithms, which give the same order as Go for any comparator, including ties and comparators that are
/// not strict weak orderings (comparisons with NaN).
/// Ported from the Go standard library `sort/zsortfunc.go` and `sort/sort.go` (BSD-3-Clause), Go 1.26. `sort.Sort`,
/// `sort.Slice`, `slices.Sort` and `slices.SortFunc` are generated from one template, so `pdqsort` reproduces them
/// all, and `stable` reproduces `sort.Stable`, `sort.SliceStable` and `slices.SortStableFunc`.
///
/// The `Data` of the index-based functions has `bool less(ptrdiff_t i, ptrdiff_t j)` and `void swap(ptrdiff_t i, ptrdiff_t j)`,
/// as Go's `sort.Interface`. The iterator-based functions take `bool less(const T & a, const T & b)`, as the closure of
/// `sort.Slice(x, func(i, j int) bool { return less(x[i], x[j]) })`.
namespace DB::GoCompat
{

namespace detail::sort
{

enum class SortedHint
{
    Unknown,
    Increasing,
    Decreasing,
};

template <typename Data>
void insertionSort(Data & data, ptrdiff_t a, ptrdiff_t b)
{
    for (ptrdiff_t i = a + 1; i < b; ++i)
        for (ptrdiff_t j = i; j > a && data.less(j, j - 1); --j)
            data.swap(j, j - 1);
}

template <typename Data>
void siftDown(Data & data, ptrdiff_t lo, ptrdiff_t hi, ptrdiff_t first)
{
    ptrdiff_t root = lo;
    while (true)
    {
        ptrdiff_t child = 2 * root + 1;
        if (child >= hi)
            break;
        if (child + 1 < hi && data.less(first + child, first + child + 1))
            ++child;
        if (!data.less(first + root, first + child))
            return;
        data.swap(first + root, first + child);
        root = child;
    }
}

template <typename Data>
void heapSort(Data & data, ptrdiff_t a, ptrdiff_t b)
{
    ptrdiff_t first = a;
    ptrdiff_t lo = 0;
    ptrdiff_t hi = b - a;

    for (ptrdiff_t i = (hi - 1) / 2; i >= 0; --i)
        siftDown(data, i, hi, first);

    for (ptrdiff_t i = hi - 1; i >= 0; --i)
    {
        data.swap(first, first + i);
        siftDown(data, lo, i, first);
    }
}

template <typename Data>
std::pair<ptrdiff_t, bool> partition(Data & data, ptrdiff_t a, ptrdiff_t b, ptrdiff_t pivot)
{
    data.swap(a, pivot);
    ptrdiff_t i = a + 1;
    ptrdiff_t j = b - 1;

    while (i <= j && data.less(i, a))
        ++i;
    while (i <= j && !data.less(j, a))
        --j;
    if (i > j)
    {
        data.swap(j, a);
        return {j, true};
    }
    data.swap(i, j);
    ++i;
    --j;

    while (true)
    {
        while (i <= j && data.less(i, a))
            ++i;
        while (i <= j && !data.less(j, a))
            --j;
        if (i > j)
            break;
        data.swap(i, j);
        ++i;
        --j;
    }
    data.swap(j, a);
    return {j, false};
}

template <typename Data>
ptrdiff_t partitionEqual(Data & data, ptrdiff_t a, ptrdiff_t b, ptrdiff_t pivot)
{
    data.swap(a, pivot);
    ptrdiff_t i = a + 1;
    ptrdiff_t j = b - 1;

    while (true)
    {
        while (i <= j && !data.less(a, i))
            ++i;
        while (i <= j && data.less(a, j))
            --j;
        if (i > j)
            break;
        data.swap(i, j);
        ++i;
        --j;
    }
    return i;
}

template <typename Data>
bool partialInsertionSort(Data & data, ptrdiff_t a, ptrdiff_t b)
{
    constexpr int max_steps = 5;
    constexpr ptrdiff_t shortest_shifting = 50;
    ptrdiff_t i = a + 1;
    for (int step = 0; step < max_steps; ++step)
    {
        while (i < b && !data.less(i, i - 1))
            ++i;

        if (i == b)
            return true;

        if (b - a < shortest_shifting)
            return false;

        data.swap(i, i - 1);

        /// Shift the smaller one to the left. Go's loop runs down to index 1, not to `a`.
        if (i - a >= 2)
        {
            for (ptrdiff_t j = i - 1; j >= 1; --j)
            {
                if (!data.less(j, j - 1))
                    break;
                data.swap(j, j - 1);
            }
        }
        /// Shift the greater one to the right.
        if (b - i >= 2)
        {
            for (ptrdiff_t j = i + 1; j < b; ++j)
            {
                if (!data.less(j, j - 1))
                    break;
                data.swap(j, j - 1);
            }
        }
    }
    return false;
}

template <typename Data>
void breakPatterns(Data & data, ptrdiff_t a, ptrdiff_t b)
{
    ptrdiff_t length = b - a;
    if (length >= 8)
    {
        UInt64 random = static_cast<UInt64>(length);
        UInt64 modulus = UInt64{1} << std::bit_width(static_cast<UInt64>(length));

        for (ptrdiff_t idx = a + (length / 4) * 2 - 1; idx <= a + (length / 4) * 2 + 1; ++idx)
        {
            random ^= random << 13;
            random ^= random >> 7;
            random ^= random << 17;
            auto other = static_cast<ptrdiff_t>(random & (modulus - 1));
            if (other >= length)
                other -= length;
            data.swap(idx, a + other);
        }
    }
}

template <typename Data>
std::pair<ptrdiff_t, ptrdiff_t> order2(Data & data, ptrdiff_t a, ptrdiff_t b, int & swaps)
{
    if (data.less(b, a))
    {
        ++swaps;
        return {b, a};
    }
    return {a, b};
}

template <typename Data>
ptrdiff_t median(Data & data, ptrdiff_t a, ptrdiff_t b, ptrdiff_t c, int & swaps)
{
    std::tie(a, b) = order2(data, a, b, swaps);
    std::tie(b, c) = order2(data, b, c, swaps);
    std::tie(a, b) = order2(data, a, b, swaps);
    return b;
}

template <typename Data>
ptrdiff_t medianAdjacent(Data & data, ptrdiff_t a, int & swaps)
{
    return median(data, a - 1, a, a + 1, swaps);
}

template <typename Data>
std::pair<ptrdiff_t, SortedHint> choosePivot(Data & data, ptrdiff_t a, ptrdiff_t b)
{
    constexpr ptrdiff_t shortest_ninther = 50;
    constexpr int max_swaps = 4 * 3;

    ptrdiff_t l = b - a;

    int swaps = 0;
    ptrdiff_t i = a + l / 4 * 1;
    ptrdiff_t j = a + l / 4 * 2;
    ptrdiff_t k = a + l / 4 * 3;

    if (l >= 8)
    {
        if (l >= shortest_ninther)
        {
            i = medianAdjacent(data, i, swaps);
            j = medianAdjacent(data, j, swaps);
            k = medianAdjacent(data, k, swaps);
        }
        j = median(data, i, j, k, swaps);
    }

    if (swaps == 0)
        return {j, SortedHint::Increasing};
    if (swaps == max_swaps)
        return {j, SortedHint::Decreasing};
    return {j, SortedHint::Unknown};
}

template <typename Data>
void reverseRange(Data & data, ptrdiff_t a, ptrdiff_t b)
{
    ptrdiff_t i = a;
    ptrdiff_t j = b - 1;
    while (i < j)
    {
        data.swap(i, j);
        ++i;
        --j;
    }
}

template <typename Data>
void pdqsort(Data & data, ptrdiff_t a, ptrdiff_t b, int limit)
{
    constexpr ptrdiff_t max_insertion = 12;

    bool was_balanced = true;
    bool was_partitioned = true;

    while (true)
    {
        ptrdiff_t length = b - a;

        if (length <= max_insertion)
        {
            insertionSort(data, a, b);
            return;
        }

        if (limit == 0)
        {
            heapSort(data, a, b);
            return;
        }

        if (!was_balanced)
        {
            breakPatterns(data, a, b);
            --limit;
        }

        auto [pivot, hint] = choosePivot(data, a, b);
        if (hint == SortedHint::Decreasing)
        {
            reverseRange(data, a, b);
            pivot = (b - 1) - (pivot - a);
            hint = SortedHint::Increasing;
        }

        if (was_balanced && was_partitioned && hint == SortedHint::Increasing)
        {
            if (partialInsertionSort(data, a, b))
                return;
        }

        if (a > 0 && !data.less(a - 1, pivot))
        {
            a = partitionEqual(data, a, b, pivot);
            continue;
        }

        auto [mid, already_partitioned] = partition(data, a, b, pivot);
        was_partitioned = already_partitioned;

        ptrdiff_t left_len = mid - a;
        ptrdiff_t right_len = b - mid;
        ptrdiff_t balance_threshold = length / 8;
        if (left_len < right_len)
        {
            was_balanced = left_len >= balance_threshold;
            pdqsort(data, a, mid, limit);
            a = mid + 1;
        }
        else
        {
            was_balanced = right_len >= balance_threshold;
            pdqsort(data, mid + 1, b, limit);
            b = mid;
        }
    }
}

template <typename Data>
void swapRange(Data & data, ptrdiff_t a, ptrdiff_t b, ptrdiff_t n)
{
    for (ptrdiff_t i = 0; i < n; ++i)
        data.swap(a + i, b + i);
}

template <typename Data>
void rotate(Data & data, ptrdiff_t a, ptrdiff_t m, ptrdiff_t b)
{
    ptrdiff_t i = m - a;
    ptrdiff_t j = b - m;

    while (i != j)
    {
        if (i > j)
        {
            swapRange(data, m - i, m, j);
            i -= j;
        }
        else
        {
            swapRange(data, m - i, m + j - i, i);
            j -= i;
        }
    }
    swapRange(data, m - i, m, i);
}

template <typename Data>
void symMerge(Data & data, ptrdiff_t a, ptrdiff_t m, ptrdiff_t b)
{
    if (m - a == 1)
    {
        ptrdiff_t i = m;
        ptrdiff_t j = b;
        while (i < j)
        {
            ptrdiff_t h = (i + j) >> 1;
            if (data.less(h, a))
                i = h + 1;
            else
                j = h;
        }
        for (ptrdiff_t k = a; k < i - 1; ++k)
            data.swap(k, k + 1);
        return;
    }

    if (b - m == 1)
    {
        ptrdiff_t i = a;
        ptrdiff_t j = m;
        while (i < j)
        {
            ptrdiff_t h = (i + j) >> 1;
            if (!data.less(m, h))
                i = h + 1;
            else
                j = h;
        }
        for (ptrdiff_t k = m; k > i; --k)
            data.swap(k, k - 1);
        return;
    }

    ptrdiff_t mid = (a + b) >> 1;
    ptrdiff_t n = mid + m;
    ptrdiff_t start;
    ptrdiff_t r;
    if (m > mid)
    {
        start = n - b;
        r = mid;
    }
    else
    {
        start = a;
        r = m;
    }
    ptrdiff_t p = n - 1;

    while (start < r)
    {
        ptrdiff_t c = (start + r) >> 1;
        if (!data.less(p - c, c))
            start = c + 1;
        else
            r = c;
    }

    ptrdiff_t end = n - start;
    if (start < m && m < end)
        rotate(data, start, m, end);
    if (a < start && start < mid)
        symMerge(data, a, start, mid);
    if (mid < end && end < b)
        symMerge(data, mid, end, b);
}

template <typename Data>
void stable(Data & data, ptrdiff_t n)
{
    ptrdiff_t block_size = 20;
    ptrdiff_t a = 0;
    ptrdiff_t b = block_size;
    while (b <= n)
    {
        insertionSort(data, a, b);
        a = b;
        b += block_size;
    }
    insertionSort(data, a, n);

    while (block_size < n)
    {
        a = 0;
        b = 2 * block_size;
        while (b <= n)
        {
            symMerge(data, a, a + block_size, b);
            a = b;
            b += 2 * block_size;
        }
        if (ptrdiff_t m = a + block_size; m < n)
            symMerge(data, a, m, n);
        block_size *= 2;
    }
}

template <typename It, typename Less>
struct IteratorData
{
    It first;
    Less & less_func;

    bool less(ptrdiff_t i, ptrdiff_t j) { return less_func(first[i], first[j]); }
    void swap(ptrdiff_t i, ptrdiff_t j)
    {
        using std::swap;
        swap(first[i], first[j]);
    }
};

}

/// `sort.Sort(data)` over `n` elements.
template <typename Data>
void sortData(Data & data, ptrdiff_t n)
{
    if (n <= 1)
        return;
    detail::sort::pdqsort(data, 0, n, std::bit_width(static_cast<UInt64>(n)));
}

/// `sort.Stable(data)` over `n` elements.
template <typename Data>
void sortDataStable(Data & data, ptrdiff_t n)
{
    detail::sort::stable(data, n);
}

/// `sort.Slice(x, less)`, `slices.SortFunc(x, cmp)` (with `less = cmp(a, b) < 0`).
template <typename It, typename Less>
void sortSlice(It first, It last, Less less)
{
    detail::sort::IteratorData<It, Less> data{first, less};
    auto n = static_cast<ptrdiff_t>(std::distance(first, last));
    detail::sort::pdqsort(data, 0, n, std::bit_width(static_cast<UInt64>(n)));
}

/// `sort.SliceStable(x, less)`, `slices.SortStableFunc(x, cmp)`.
template <typename It, typename Less>
void sortSliceStable(It first, It last, Less less)
{
    detail::sort::IteratorData<It, Less> data{first, less};
    detail::sort::stable(data, static_cast<ptrdiff_t>(std::distance(first, last)));
}

/// `cmp.Less` for floats: NaN is less than any other value.
inline bool float64Less(Float64 x, Float64 y)
{
    return (x != x && y == y) || x < y;
}

/// `sort.Float64s(x)` and `slices.Sort(x)` for floats.
template <typename It>
void sortFloat64s(It first, It last)
{
    sortSlice(first, last, float64Less);
}

/// `sort.Strings(x)` and `slices.Sort(x)` for strings and other ordered types.
template <typename It>
void sortOrdered(It first, It last)
{
    sortSlice(first, last, [](const auto & x, const auto & y) { return x < y; });
}

/// `sort.SliceIsSorted(x, less)` and `sort.IsSorted(data)`.
template <typename It, typename Less>
bool isSorted(It first, It last, Less less)
{
    auto n = static_cast<ptrdiff_t>(std::distance(first, last));
    for (ptrdiff_t i = n - 1; i > 0; --i)
        if (less(first[i], first[i - 1]))
            return false;
    return true;
}

}
