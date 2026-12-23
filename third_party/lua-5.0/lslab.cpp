/*
** OpenSupCom: a Lua state's own allocator for small blocks (lslab.h).
*/

#include "lslab.h"

#include <cstdint>
#include <cstdlib>
#include <new>
#if defined(_WIN32)
#include <malloc.h>
#endif

/* A sanitizer finds a use after a free only in malloc's own blocks. */
#if defined(__SANITIZE_ADDRESS__)
#define SLAB_OFF 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
#define SLAB_OFF 1
#endif
#endif

namespace {

constexpr size_t kPage = 16 * 1024;
constexpr size_t kFirstChunk = 4;   // pages: a small state's
constexpr size_t kLastChunk = 64;   // pages: 1 MiB at a time
constexpr size_t kFine = 128;       // blocks up to this go by 8 bytes, the rest by 16
constexpr size_t kClasses = kFine / 8 + (SLAB_MAX - kFine) / 16;

struct Page {
  Page *next;  // of its class's pages with room, or of the empty ones
  Page *prev;
  void *free;  // the blocks given back
  char *fresh;  // the blocks never given out: from here to `end'
  char *end;
  uint32_t used;
  uint32_t cls;
};

struct Chunk {
  Chunk *next;
  void *memory;
};

size_t class_of (size_t size) {
  return size <= kFine ? (size + 7) / 8 - 1 : kFine / 8 + (size - kFine + 15) / 16 - 1;
}

size_t size_of_class (size_t cls) {
  return cls < kFine / 8 ? (cls + 1) * 8 : kFine + (cls + 1 - kFine / 8) * 16;
}

void *aligned_pages (size_t pages) {
#if defined(_WIN32)
  return _aligned_malloc(pages * kPage, kPage);
#else
  return std::aligned_alloc(kPage, pages * kPage);
#endif
}

void free_pages (void *memory) {
#if defined(_WIN32)
  _aligned_free(memory);
#else
  std::free(memory);
#endif
}

}  // namespace

struct Slab {
  Page *room[kClasses] = {};  // each class's pages with a block to give
  Page *empty = nullptr;
  char *next_page = nullptr;  // the last chunk's pages not used yet
  char *chunk_end = nullptr;
  Chunk *chunks = nullptr;
  size_t chunk_pages = kFirstChunk;
  size_t reserved = 0;
};

namespace {

void link (Page *&head, Page *p) {
  p->prev = nullptr;
  p->next = head;
  if (head != nullptr) head->prev = p;
  head = p;
}

void unlink (Page *&head, Page *p) {
  if (p->prev != nullptr) p->prev->next = p->next;
  else head = p->next;
  if (p->next != nullptr) p->next->prev = p->prev;
}

bool has_room (const Page *p, size_t size) {
  return p->free != nullptr || static_cast<size_t>(p->end - p->fresh) >= size;
}

Page *take_page (Slab *s, size_t cls) {
  char *at;
  if (s->empty != nullptr) {
    at = reinterpret_cast<char *>(s->empty);
    s->empty = s->empty->next;
  }
  else {
    if (s->next_page == s->chunk_end) {
      auto *chunk = static_cast<Chunk *>(std::malloc(sizeof(Chunk)));
      if (chunk == nullptr) return nullptr;
      chunk->memory = aligned_pages(s->chunk_pages);
      if (chunk->memory == nullptr) {
        std::free(chunk);
        return nullptr;
      }
      chunk->next = s->chunks;
      s->chunks = chunk;
      s->next_page = static_cast<char *>(chunk->memory);
      s->chunk_end = s->next_page + s->chunk_pages * kPage;
      s->reserved += s->chunk_pages * kPage;
      if (s->chunk_pages < kLastChunk) s->chunk_pages *= 2;
    }
    at = s->next_page;
    s->next_page += kPage;
  }
  auto *p = new (at) Page;
  p->free = nullptr;
  p->fresh = at + sizeof(Page);
  p->end = at + kPage;
  p->used = 0;
  p->cls = static_cast<uint32_t>(cls);
  link(s->room[cls], p);
  return p;
}

}  // namespace


Slab *luaA_new (void) {
  return new (std::nothrow) Slab;
}


void luaA_delete (Slab *s) {
  if (s == nullptr) return;
  while (s->chunks != nullptr) {
    Chunk *chunk = s->chunks;
    s->chunks = chunk->next;
    free_pages(chunk->memory);
    std::free(chunk);
  }
  delete s;
}


void *luaA_alloc (Slab *s, size_t size) {
#if defined(SLAB_OFF)
  (void)s;
  return std::malloc(size);
#else
  const size_t cls = class_of(size);
  const size_t block = size_of_class(cls);
  Page *p = s->room[cls];
  void *b;
  if (p == nullptr && (p = take_page(s, cls)) == nullptr) return nullptr;
  if (p->free != nullptr) {
    b = p->free;
    p->free = *static_cast<void **>(b);
  }
  else {
    b = p->fresh;
    p->fresh += block;
  }
  p->used++;
  if (!has_room(p, block)) unlink(s->room[cls], p);
  return b;
#endif
}


void luaA_free (Slab *s, void *b, size_t size) {
#if defined(SLAB_OFF)
  (void)s;
  (void)size;
  std::free(b);
#else
  auto *p = reinterpret_cast<Page *>(reinterpret_cast<uintptr_t>(b) & ~(uintptr_t{kPage} - 1));
  const size_t cls = class_of(size);
  const bool was_full = !has_room(p, size_of_class(cls));
  *static_cast<void **>(b) = p->free;
  p->free = b;
  p->used--;
  if (was_full) {
    link(s->room[cls], p);
  }
  else if (p->used == 0 && (p->next != nullptr || p->prev != nullptr)) {
    /* (a class keeps its last page: one block coming and going would
       otherwise take and leave a page each time) */
    unlink(s->room[cls], p);
    p->next = s->empty;
    s->empty = p;
  }
#endif
}


int luaA_fits (size_t osize, size_t size) {
#if defined(SLAB_OFF)
  (void)osize;
  (void)size;
  return 0;
#else
  return class_of(osize) == class_of(size);
#endif
}


size_t luaA_reserved (const Slab *s) {
  return s->reserved;
}
