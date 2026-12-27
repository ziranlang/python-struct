# Native scalars in Python memory views

CPython 3.13.5 served as the executable reference for typed reads, writes,
range errors and byte offsets. The BSD-3-Clause C99 adapter shares the
existing native record codec and `ziran/bytes` IEEE 754 helpers. It follows
the same little-endian, 64-bit layout used by this package on all targets.
The codec belongs to a Python numeric binding so 64-bit integers retain
precision and floats retain their Python representation.

A view reports type and range errors separately. Assigning an overflowing
binary32 value can produce infinity, while binary16 rejects overflow.
`pack_into` validates a writable contiguous buffer and addresses its storage
in bytes, including when the view starts partway through the exporter.
