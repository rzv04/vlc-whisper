# Cap look-ahead speech chunks at five seconds

## Outcome
The local-file worker forces a speech chunk by 80,000 decoded samples at 16 kHz.

## Scope and contract
Source decoder -> timestamped audio buffer -> VAD boundary -> worker inference. The worker continues to own the buffer and EOF flush. The natural-cut search starts at four seconds so it can still find a pause before the cap.

## Failure and lifecycle
Decoder retry, session failure, seek reset, and EOF handling retain their existing semantics. The cap bounds decoded audio per inference window and does not specify wall-clock latency.

## Tests first
Exercise the five-second boundary with uninterrupted signal through the energy fallback. Run the existing VAD and worker lifecycle tests, memory check, and Windows packaging build.
