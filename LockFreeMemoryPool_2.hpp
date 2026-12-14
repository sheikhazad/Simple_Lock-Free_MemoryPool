// LockFreeMemoryPool_2.hpp
// Lock-Free Fixed-Size Memory Pool
//
// IMPORTANT:
// Unlike LockFreeMemoryPool.hpp, this implementation does not use
// static thread_local cache variables.
//
// Each instance maintains its own independent global free list.
// Therefore, instances of the same template specialization do not
// share cached nodes or allocated storage.
// Implementation is not ABA safe


#pragma once
#include <cstddef>   // std::size_t, std::byte
#include <atomic>    // std::atomic
#include <new>       // placement new
#include <cstdlib>   // std::aligned_alloc, std::free

constexpr std::size_t CACHE_LINE = 64;

/**
 * Lock-free fixed-size memory pool.
 *
 * Key properties:
 * - Preallocates N objects of type T.
 * - Lock-free global free list (CAS).
 * - No dynamic fallback: allocation returns nullptr when pool is exhausted.
 */
template<typename T, std::size_t poolSize>
class LockFreeMemoryPool {
    
    //1. No need for alignas():
    // - FreeNode contains only a pointer, so default alignment (alignof(FreeNode)) is sufficient
    // - Nodes are not concurrently accessed in a way that would cause false sharing
    // - Cache-line alignment would increase memory footprint without benefit here
    //2. Also `next` does not need to be atomic:
    // - It is written by a single thread before the node is published to the free list
    // - After publication, it is only read (never modified) by other threads
    // - Synchronization is provided by atomic operations on `_freeList` (CAS with acquire/release)
    struct FreeNode { FreeNode* next; };
    // Global lock-free free list head (aligned to avoid false sharing)
    alignas(CACHE_LINE) std::atomic<FreeNode*> _freeList;

    // Raw contiguous storage for N objects.
    // Use std::byte* rather than T* because the pool manages raw memory,
    // not constructed T objects. Return T* to the client when storage is allocated.
    std::byte* _byteBuffer;

   /******** REMOVED TO AVOID SHARING SAME CACHE AMONG ALL INSTANCES OF SAME CLASS SPECIALISATION WITHIN SAME THREAD******
    // Per-thread fast-path cache (no atomics needed)
    //static data members belong to the class, not the object (unlike non-static)
    //A thread‑local cache must not belong to a specific pool instance.
    //It must belong to the thread, independent of how many pool objects exist.
    static inline thread_local FreeNode* _localCache = nullptr;
    static inline thread_local std::size_t _localCacheCount = 0;

    static constexpr std::size_t LOCAL_CACHE_LIMIT = 32;
    static constexpr std::size_t BATCH_FLUSH_SIZE  = 16; 
    ********************************************************************************************************************/

    //round up sizeof(T) to next multiple of alignof(T)
    //i.e. smallest number ≥ sizeof(T) that is a multiple of alignof(T)
    /* Example:
       sizeof(T) = 24
       alignof(T) = 16
       Step 1: 24 + 16 - 1 = 39
       Step 2:
         alignof(T)       = 00010000  (16)
         alignof(T) - 1   = 00001111  (15)
         ~(alignof(T)-1)  = 11110000
       Step 3:
         39               = 00100111
         Mask             = 11110000
                            --------
         Result           = 00100000  (32)
     *//*
    static constexpr std::size_t roundUpToNextAlignofT()
    {
        return (sizeof(T) + alignof(T) - 1) & 
                ~(alignof(T) - 1);
    }*/
    
    static constexpr std::size_t STRIDE_SIZE =
        sizeof(T) > sizeof(FreeNode)
            ? sizeof(T)
            : sizeof(FreeNode);

    static constexpr std::size_t STRIDE_ALIGNMENT =
        alignof(T) > alignof(FreeNode)
            ? alignof(T)
            : alignof(FreeNode);


    static constexpr std::size_t ALLOCATION_ALIGNMENT =
    CACHE_LINE > STRIDE_ALIGNMENT ? CACHE_LINE : STRIDE_ALIGNMENT;
    
    static constexpr std::size_t stride() noexcept
    {
        return (STRIDE_SIZE + STRIDE_ALIGNMENT - 1)
               & ~(STRIDE_ALIGNMENT - 1);
    }

    // Total bytes required for N objects
    static constexpr std::size_t total_bytes() noexcept {
        //return poolSize * sizeof(T);
        //If stride > sizeof(T), we need poolSize * stride 
        //not poolSize * sizeof(T)
        //constexpr std::size_t stride = roundUpToNextAlignofT();
        constexpr std::size_t slot_stride = stride();
        return poolSize * slot_stride;
    }


public:
    
    LockFreeMemoryPool(const LockFreeMemoryPool&) = delete;
    LockFreeMemoryPool& operator=(const LockFreeMemoryPool&) = delete;
    LockFreeMemoryPool(LockFreeMemoryPool&&) = delete;
    LockFreeMemoryPool& operator=(LockFreeMemoryPool&&) = delete;

    LockFreeMemoryPool() {
        // aligned_alloc requires size to be a multiple of alignment
        std::size_t size = total_bytes();

        /*Example:
        size = 240
        CACHE_LINE = 64
        size % CACHE_LINE = 240 % 64 = 48
        size += 64 - 48
        size += 16
        size = 256
        256 % 64 = 0
        So 256 is a valid size for aligned_alloc(64, 256)
        */
        /* aligned_alloc() needs size to be a multiple of alignment.
           Aligned operator new[] does NOT need size to be a multiple of alignment.
        if (size % CACHE_LINE != 0)
            size += CACHE_LINE - (size % CACHE_LINE);
        */

        // Allocate cache-line-aligned storage
        //_byteBuffer = static_cast<std::byte*>(std::aligned_alloc(CACHE_LINE, size));
        //_byteBuffer = static_cast<std::byte*>(::operator new[](size, std::align_val_t{CACHE_LINE}, std::nothrow));
        //if (!_byteBuffer) throw std::bad_alloc{}; => align_alloc() returns nullptr on allocation failure but 
        //::operator new throw bad_alloc{} already by default [ without std::nothrow ]
        //_byteBuffer = static_cast<std::byte*>(::operator new[](size, std::align_val_t{CACHE_LINE})); //Array allocation is also correct

        
        /*At this point:
        - We have allocated size bytes.
        - The starting address is aligned to 64 bytes.
        - We have not constructed any T objects.
        - The memory is simply available for our pool to manage. */
        //Give me at least 'size' bytes whose starting address is aligned to ALLOCATION_ALIGNMENT bytes.
        _byteBuffer = static_cast<std::byte*>(::operator new(size, std::align_val_t{ALLOCATION_ALIGNMENT}) );
        

        // divide memory in _byteBuffer into fixed-size slots.
        // Each slot temporarily stores a FreeNode when it is available in the free list.
        // When a client allocates a slot, we return its address as T*:
        FreeNode* head = nullptr;
        //constexpr std::size_t stride = roundUpToNextAlignofT();
        constexpr std::size_t slot_stride = stride();
        for (std::size_t i = 0; i < poolSize; ++i) {
            /*T may require alignment greater than 1:
             * alignof(T) could be 8, 16, 32, etc.
             * _byteBuffer + i * sizeof(T) does NOT guarantee alignment
            */
            //auto* new_node = reinterpret_cast<FreeNode*>(_byteBuffer + i * sizeof(T));
            auto* new_node = reinterpret_cast<FreeNode*>(_byteBuffer + i * slot_stride);
            new_node->next = head;
            head = new_node;
        }

        //No need for release as :
        //* no other thread can legally observe _freeList yet
        //* the object is not “published” to other threads during construction
        _freeList.store(head, std::memory_order_relaxed);
    }

    ~LockFreeMemoryPool() {
        //Cant use delte[] as malloc/calloc/aligned_alloc needs free()
        //std::free(_byteBuffer);
        //::operator delete[]( _byteBuffer, std::align_val_t{CACHE_LINE}); //Array allocation is also correct
        ::operator delete(_byteBuffer, std::align_val_t{ALLOCATION_ALIGNMENT});
    }

    /**
     * Allocate raw storage for one T.
     * Returns nullptr if the pool is exhausted.
     */
    T* allocate() noexcept {

      /******** REMOVED TO AVOID SHARING SAME CACHE AMONG ALL INSTANCES OF SAME CLASS SPECIALISATION WITHIN SAME THREAD******
        // Fast path: thread-local cache (no atomics)
        if (_localCache) {
            FreeNode* n = _localCache;
            _localCache = n->next;
            _localCacheCount-- ;
            //When a client allocates a slot, we return its address as T*
            return reinterpret_cast<T*>(n);
        }
      ********************************************************************************************************************/

        // Slow path: global lock-free free list
        // Can be outside while() as wrong old_head will be updated by CAS failure.
        // Acquire pairs with release publication in deallocate().
        FreeNode* old_head = _freeList.load(std::memory_order_acquire);
        while (old_head)
        {
            FreeNode* new_head = old_head->next; //(A) Dereference old_head to read "next" means need to synchronise with the one which published in (B)
        
            if (_freeList.compare_exchange_weak(
                    old_head,
                    new_head,
                    std::memory_order_acquire,
                    std::memory_order_acquire)) //(B) A failed CAS updates old_head. Next iteration dereferences old_head->next in (A) 
                                                // above, so that newly observed pointer needs acquire semantics.
            {
                return reinterpret_cast<T*>(old_head);
            }
        }
        // Pool exhausted
        return nullptr;
    }

   /******** REMOVED TO AVOID SHARING SAME CACHE AMONG ALL INSTANCES OF SAME CLASS SPECIALISATION WITHIN SAME THREAD******
    /**
     * Return storage back to the pool.
     * Returned objects go into the thread-local cache first.
     *//*
    void deallocate(T* ptr) noexcept 
    {
        auto* node = reinterpret_cast<FreeNode*>(ptr);
        // Push into thread-local cache (fast path)
        node->next = _localCache;
        _localCache = node;

        // Flush local cache so that we avoid a particular thread caches all nodes and other threads starve
        if (++_localCacheCount >= LOCAL_CACHE_LIMIT) {
            flush_local_cache(); 
        }
    }
   ********************************************************************************************************************/
     
   void deallocate(T* ptr) noexcept
   {
       if (!ptr)
          return;

       auto* node = reinterpret_cast<FreeNode*>(ptr);

       FreeNode* old_head = _freeList.load(std::memory_order_relaxed);
       while (true)
       {
           node->next = old_head;//(A) Compare with allocate().
                                  //We only copy the pointer value into node's next. 
                                  //We dont dereference old_head or read its contents.
                                  //So, (B) below doesnt need acquire

           if (_freeList.compare_exchange_weak(
                old_head, node,
                std::memory_order_release,
                std::memory_order_relaxed)) //(B)
           {
               break;
           }
       }
   }

private: 

   /******** REMOVED TO AVOID SHARING SAME CACHE AMONG ALL INSTANCES OF SAME CLASS SPECIALISATION WITHIN SAME THREAD******
    void flush_local_cache() noexcept 
    {

       if (!_localCache)
           return;

       // Find batch tail
       FreeNode* tail = _localCache;
       std::size_t count = 1;

       while (count < BATCH_FLUSH_SIZE && tail->next) {
           tail = tail->next;
           ++count;
       }

       // If only one node, skip flush
       if (count == 1)
           return;

       FreeNode* batch_head = _localCache;
       FreeNode* remaining  = tail->next;

       _localCache = remaining;
       _localCacheCount -= count;

        
        // Push batch to global list
        // Can be outside while() as wrong old_head will be updated by CAS failure.
        FreeNode* old_head = _freeList.load(std::memory_order_relaxed);
        while (true)
        {
            tail->next = old_head;
        
            if (_freeList.compare_exchange_weak(
                    old_head,
                    batch_head,
                    std::memory_order_release,
                    std::memory_order_relaxed))
            {
                break;
            }
        } //while()
        
  }
  ********************************************************************************************************************/

};

// Definition of thread-local cache pointer
/*No need as _localCache is inline 
template<typename T, std::size_t poolSize>
thread_local typename LockFreeMemoryPool<T, poolSize>::FreeNode*
    LockFreeMemoryPool<T, poolSize>::_localCache {nullptr};
*/
