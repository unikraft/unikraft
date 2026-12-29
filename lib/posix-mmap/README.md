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

On copied file mappings, `MADV_DONTNEED` reads replacement data in the
calling thread before updating each affected page. Unikraft restores the
contents from the time of the call. Linux may fetch them on the next access.
Pages that have yet to be updated keep their contents if a file read fails.
Allocating the temporary page can fail with `ENOMEM`. If another thread
unmaps or replaces the page during the read, Unikraft checks the range again
and repeats the read.

`LIBPOSIX_FDIO_VMA_FILE_COW` preserves file mappings when cloning a process
address space. Shared mappings refer to the same pinned file pages in both
address spaces. Private mappings load the file at `mmap()` time and copy a
page on the first write after cloning. `MADV_DONTNEED` prepares each
replacement in the frame that will back the mapping.

With `LIBPOSIX_MMAP_SYSV_SHM`, processes can share memory with `shmget()`,
`shmat()` and `shmdt()`. `shmctl()` supports `IPC_STAT` and `IPC_RMID`, other
commands fail with `EINVAL`. All processes count as the owner of a segment.
Segments with huge pages are not supported. An attachment can only be changed
as a whole. On Linux, `munmap()` and `mprotect()` also accept a part of it,
here they fail with `EPERM`.
