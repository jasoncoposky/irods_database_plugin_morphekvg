---- MODULE CatalogConcurrencyTrace ----
EXTENDS CatalogConcurrency, CatalogConcurrencyTraceData, Naturals, Sequences

VARIABLE specularPc

TraceInit ==
    /\ specularPc = 0
    /\ Init

TraceStepMatches(specularStep) ==
    /\ (
        \/ (specularStep.action = "CreateTicket" /\ CreateTicket)
        \/ (specularStep.action = "UseTicket" /\ UseTicket)
        \/ (specularStep.action = "RecordWriteFile" /\ RecordWriteFile)
        \/ (specularStep.action = "RecordWriteBytes" /\ RecordWriteBytes)
        \/ (specularStep.action = "CommitBatch" /\ CommitBatch)
        \/ (specularStep.action = "AtomicIncrSeq" /\ AtomicIncrSeq)
        \/ (specularStep.action = "DeleteTicket" /\ DeleteTicket)
       )
    /\ uses' = specularStep.state.uses
    /\ writeFiles' = specularStep.state.writeFiles
    /\ writeBytes' = specularStep.state.writeBytes
    /\ seq' = specularStep.state.seq
    /\ prevSeq' = specularStep.state.prevSeq
    /\ batchVersion' = specularStep.state.batchVersion
    /\ indexVersion' = specularStep.state.indexVersion
    /\ ticketActive' = specularStep.state.ticketActive

TraceNext ==
    \/ /\ specularPc < Len(Trace)
       /\ specularPc' = specularPc + 1
       /\ TraceStepMatches(Trace[specularPc + 1])
    \/ /\ specularPc = Len(Trace)
       /\ UNCHANGED <<specularPc, vars>>

TraceSpec == TraceInit /\ [][TraceNext]_<<specularPc, vars>>

====
