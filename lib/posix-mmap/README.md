# posix-mmap

This library implements the POSIX memory mapping related functions such as
`mmap()`, `mprotect()`, and `madvise()`. The implementation is basically just
a wrapper around `ukvmem`.

With `LIBPOSIX_FDIO_VMA_SHARED`, native file descriptors can map the resident
pages of eager RAMFS and of VirtioFS with I/O memory and eager backing. A
read-only mapping uses a copy if the backend cannot pin the requested range
or the range extends past the last file page. Writable shared mappings
require a writable descriptor and pages within that limit.

`MS_SYNC` flushes shared file backing. VirtioFS may write back all cached
pages for a file that has been writable, so concurrent writes by the host
can be overwritten. `MS_ASYNC` returns immediately. Any error from the last
unmap's writeback is reported once by the next `msync()` or `fsync()`.

Truncation preserves already mapped pages. It zeroes bytes beyond the new
end and limits writeback to the current file size. Linux raises `SIGBUS`
when accessing a mapped page entirely beyond the end of the file. Unikraft
keeps that page accessible while the mapping holds it.
