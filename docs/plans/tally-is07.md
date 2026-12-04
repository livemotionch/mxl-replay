# Tally over NMOS IS-07

This design note is replaced by the Livemotion stack's plan, `docs/tally-is07.md` in
`livemotionch/lm-mxl-stack` ("Tally over IS-07, everywhere"): the orchestrator computes one tally per
Source and publishes it as IS-07 sources; the replay takes it with IS-07 receivers per channel and per
camera. What the replay implements is in `SPECIFICATION.md` §8.8 and §9 and `IMPLEMENTATION_PLAN.md`
deviation 76.
