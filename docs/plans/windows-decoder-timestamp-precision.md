# Preserve Windows decoder timestamp precision

## Outcome
Contiguous 16 kHz PCM keeps its media timeline across Media Foundation samples and decoder reads.

## Contract
Media Foundation timestamps -> decoder sample clock and leftover PCM -> microsecond read timestamp -> worker audio buffer. Keep the decoder clock in 100 ns units until publishing each read. A seek clears retained PCM and resets the clock. Existing EOF, retry, and error states retain their semantics. Continue to honor source timestamps where the decoder anchors reads.

## Tests first
Run the decoder clock through the worker buffer with odd sample runs that reproduce the observed 93–94 µs drift. Verify contiguous audio survives and a real timestamp jump still resets the buffer. Cross-build the Windows installer and run the Linux suite and memory checks.
