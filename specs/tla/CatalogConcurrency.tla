---- MODULE CatalogConcurrency ----
EXTENDS Naturals, Integers, Sequences, FiniteSets

CONSTANTS UsesLimit, WriteFileLimit, WriteByteLimit, MaxSeq, MaxBatches

VARIABLES uses, writeFiles, writeBytes, seq, prevSeq, batchVersion, indexVersion, ticketActive

vars == <<uses, writeFiles, writeBytes, seq, prevSeq, batchVersion, indexVersion, ticketActive>>

Init ==
    /\ uses = (0)
    /\ writeFiles = (0)
    /\ writeBytes = (0)
    /\ seq = (0)
    /\ prevSeq = (0)
    /\ batchVersion = (0)
    /\ indexVersion = (0)
    /\ ticketActive = (FALSE)

CreateTicket ==
    /\ (~ticketActive /\ batchVersion < MaxBatches)
    /\ (ticketActive' = TRUE /\ uses' = 0 /\ writeFiles' = 0 /\ writeBytes' = 0 /\ batchVersion' = batchVersion + 1 /\ indexVersion' = indexVersion + 1)
    /\ UNCHANGED <<seq, prevSeq>>

UseTicket ==
    /\ (ticketActive /\ uses < UsesLimit)
    /\ (uses' = uses + 1)
    /\ UNCHANGED <<writeFiles, writeBytes, seq, prevSeq, batchVersion, indexVersion, ticketActive>>

RecordWriteFile ==
    /\ (ticketActive /\ writeFiles < WriteFileLimit)
    /\ (writeFiles' = writeFiles + 1)
    /\ UNCHANGED <<uses, writeBytes, seq, prevSeq, batchVersion, indexVersion, ticketActive>>

RecordWriteBytes ==
    /\ (ticketActive /\ writeBytes < WriteByteLimit)
    /\ (\E delta \in 1..(WriteByteLimit - writeBytes) : writeBytes' = writeBytes + delta)
    /\ UNCHANGED <<uses, writeFiles, seq, prevSeq, batchVersion, indexVersion, ticketActive>>

CommitBatch ==
    /\ (batchVersion < MaxBatches)
    /\ (batchVersion' = batchVersion + 1 /\ indexVersion' = indexVersion + 1)
    /\ UNCHANGED <<uses, writeFiles, writeBytes, seq, prevSeq, ticketActive>>

AtomicIncrSeq ==
    /\ (seq < MaxSeq)
    /\ (prevSeq' = seq /\ seq' = seq + 1)
    /\ UNCHANGED <<uses, writeFiles, writeBytes, batchVersion, indexVersion, ticketActive>>

DeleteTicket ==
    /\ (ticketActive /\ batchVersion < MaxBatches)
    /\ (ticketActive' = FALSE /\ uses' = 0 /\ writeFiles' = 0 /\ writeBytes' = 0 /\ batchVersion' = batchVersion + 1 /\ indexVersion' = indexVersion + 1)
    /\ UNCHANGED <<seq, prevSeq>>

Next ==
    \/ CreateTicket
    \/ UseTicket
    \/ RecordWriteFile
    \/ RecordWriteBytes
    \/ CommitBatch
    \/ AtomicIncrSeq
    \/ DeleteTicket

Spec == Init /\ [][Next]_vars

NoTicketUsesOverrun ==
    (uses <= UsesLimit)

NoWriteFileOverrun ==
    (writeFiles <= WriteFileLimit)

NoWriteByteOverrun ==
    (writeBytes <= WriteByteLimit)

AtomicBatchVisibility ==
    (batchVersion = indexVersion)

MonotonicSequence ==
    (seq >= prevSeq /\ prevSeq >= 0)

====
