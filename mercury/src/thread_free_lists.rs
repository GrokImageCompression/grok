use std::alloc::{GlobalAlloc, Layout, System};
use std::cell::Cell;
use std::ptr;

const NARROW_ALIGN_BYTES: usize = 16;
// mercury's simd row buffers use 64 byte alignment
const SIMD_ALIGN_BYTES: usize = 64;
const LARGEST_CACHED_BYTES: usize = 4096;
const NARROW_CLASS_COUNT: usize = LARGEST_CACHED_BYTES / NARROW_ALIGN_BYTES;
const CLASS_COUNT: usize = NARROW_CLASS_COUNT + LARGEST_CACHED_BYTES / SIMD_ALIGN_BYTES;
const THREAD_LIMIT_BYTES: usize = 64 * 1024;

#[derive(Clone, Copy, PartialEq)]
enum ThreadState {
    Unregistered,
    Registering,
    Live,
    Exited,
}

struct FreeLists {
    heads: [Cell<*mut u8>; CLASS_COUNT],
    cached_bytes: Cell<usize>,
    state: Cell<ThreadState>,
}

struct ExitFlush;

impl Drop for ExitFlush {
    fn drop(&mut self) {
        FREE_LISTS.with(|lists| {
            lists.state.set(ThreadState::Exited);
            for (class, head) in lists.heads.iter().enumerate() {
                let mut block = head.replace(ptr::null_mut());
                while !block.is_null() {
                    // Safety: every listed block came from System with its class layout and holds the next link
                    let next = unsafe { block.cast::<*mut u8>().read() };
                    unsafe { System.dealloc(block, class_layout(class)) };
                    block = next;
                }
            }
            lists.cached_bytes.set(0);
        });
    }
}

thread_local! {
    static FREE_LISTS: FreeLists = const {
        FreeLists {
            heads: [const { Cell::new(ptr::null_mut()) }; CLASS_COUNT],
            cached_bytes: Cell::new(0),
            state: Cell::new(ThreadState::Unregistered),
        }
    };
    static EXIT_FLUSH: ExitFlush = const { ExitFlush };
}

fn cached_class(layout: Layout) -> Option<usize> {
    let size_index = |align_bytes: usize| layout.size().saturating_sub(1) / align_bytes;
    if layout.size() > LARGEST_CACHED_BYTES || layout.align() > SIMD_ALIGN_BYTES {
        None
    } else if layout.align() <= NARROW_ALIGN_BYTES {
        Some(size_index(NARROW_ALIGN_BYTES))
    } else {
        Some(NARROW_CLASS_COUNT + size_index(SIMD_ALIGN_BYTES))
    }
}

fn class_layout(class: usize) -> Layout {
    let (index, align_bytes) = if class < NARROW_CLASS_COUNT {
        (class, NARROW_ALIGN_BYTES)
    } else {
        (class - NARROW_CLASS_COUNT, SIMD_ALIGN_BYTES)
    };
    // Safety: class sizes are nonzero multiples of their power of two alignment
    unsafe { Layout::from_size_align_unchecked((index + 1) * align_bytes, align_bytes) }
}

fn register_exit_flush(lists: &FreeLists) {
    // std allocates while it registers a thread local destructor
    lists.state.set(ThreadState::Registering);
    let registered = EXIT_FLUSH.try_with(|_| ()).is_ok();
    lists.state.set(if registered {
        ThreadState::Live
    } else {
        ThreadState::Exited
    });
}

pub struct ThreadFreeListAllocator;

unsafe impl GlobalAlloc for ThreadFreeListAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let Some(class) = cached_class(layout) else {
            return unsafe { System.alloc(layout) };
        };
        let reused = FREE_LISTS.with(|lists| {
            let block = lists.heads[class].get();
            if block.is_null() || lists.state.get() != ThreadState::Live {
                return ptr::null_mut();
            }
            // Safety: a listed block holds the next link in its first word
            lists.heads[class].set(unsafe { block.cast::<*mut u8>().read() });
            lists
                .cached_bytes
                .set(lists.cached_bytes.get() - class_layout(class).size());
            block
        });
        if reused.is_null() {
            unsafe { System.alloc(class_layout(class)) }
        } else {
            reused
        }
    }

    unsafe fn dealloc(&self, block: *mut u8, layout: Layout) {
        let Some(class) = cached_class(layout) else {
            return unsafe { System.dealloc(block, layout) };
        };
        let size = class_layout(class).size();
        let listed = FREE_LISTS.with(|lists| {
            if lists.state.get() == ThreadState::Unregistered {
                register_exit_flush(lists);
            }
            if lists.state.get() != ThreadState::Live
                || lists.cached_bytes.get() + size > THREAD_LIMIT_BYTES
            {
                return false;
            }
            // Safety: the block is at least one class step long and aligned to it, and no longer in use
            unsafe { block.cast::<*mut u8>().write(lists.heads[class].get()) };
            lists.heads[class].set(block);
            lists.cached_bytes.set(lists.cached_bytes.get() + size);
            true
        });
        if !listed {
            unsafe { System.dealloc(block, class_layout(class)) };
        }
    }

    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        if cached_class(layout).is_none() {
            return unsafe { System.alloc_zeroed(layout) };
        }
        let block = unsafe { self.alloc(layout) };
        if !block.is_null() {
            unsafe { block.write_bytes(0, layout.size()) };
        }
        block
    }

    unsafe fn realloc(&self, block: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        // Safety: GlobalAlloc callers pass a new size that forms a valid layout with the old alignment
        let new_layout = unsafe { Layout::from_size_align_unchecked(new_size, layout.align()) };
        match (cached_class(layout), cached_class(new_layout)) {
            (None, None) => return unsafe { System.realloc(block, layout, new_size) },
            (Some(old), Some(new)) if old == new => return block,
            _ => {}
        }
        let moved = unsafe { self.alloc(new_layout) };
        if !moved.is_null() {
            unsafe {
                ptr::copy_nonoverlapping(block, moved, layout.size().min(new_size));
                self.dealloc(block, layout);
            }
        }
        moved
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn freed_small_block_is_reused_by_the_same_thread() {
        for align in [8, SIMD_ALIGN_BYTES] {
            let layout = Layout::from_size_align(100, align).unwrap();
            unsafe {
                let first = ThreadFreeListAllocator.alloc(layout);
                ThreadFreeListAllocator.dealloc(first, layout);
                let second = ThreadFreeListAllocator.alloc(layout);
                assert_eq!(first, second);
                assert_eq!(second as usize % align, 0);
                ThreadFreeListAllocator.dealloc(second, layout);
            }
        }
    }

    #[test]
    fn thread_keeps_at_most_its_limit() {
        let layout = Layout::from_size_align(LARGEST_CACHED_BYTES, 8).unwrap();
        let count = THREAD_LIMIT_BYTES / LARGEST_CACHED_BYTES + 8;
        std::thread::spawn(move || unsafe {
            let blocks: Vec<*mut u8> = (0..count)
                .map(|_| ThreadFreeListAllocator.alloc(layout))
                .collect();
            for &block in &blocks {
                ThreadFreeListAllocator.dealloc(block, layout);
            }
            assert_eq!(
                FREE_LISTS.with(|lists| lists.cached_bytes.get()),
                THREAD_LIMIT_BYTES
            );
        })
        .join()
        .unwrap();
    }

    #[test]
    fn realloc_across_classes_keeps_contents() {
        let layout = Layout::from_size_align(24, 8).unwrap();
        unsafe {
            let block = ThreadFreeListAllocator.alloc(layout);
            for offset in 0..24 {
                block.add(offset).write(offset as u8);
            }
            let grown = ThreadFreeListAllocator.realloc(block, layout, 8192);
            assert!((0..24).all(|offset| grown.add(offset).read() == offset as u8));
            ThreadFreeListAllocator.dealloc(grown, Layout::from_size_align(8192, 8).unwrap());
        }
    }
}
