# Port log

Append-only. One entry per gate run: what was built, on which commit, what the
gates said. A null result is recorded the same way as a pass.

Format:

```
## YYYY-MM-DD · item · commit <sha> · build <md5>
gate: G0 build / G1 sym / G2 device / G3 visual / G4 evidence
what: one line of numbers
verdict: keep | revert | open
```

---
