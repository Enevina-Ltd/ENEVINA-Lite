# MPC model authority

The adaptive identifier keeps learning from measured observations and retains
its existing checkpoint and history. It cannot provide a model to the live
planner. A candidate is frozen from its fitted coefficients; the active and
previous control models are also immutable. All fixed lanes are monitored
against subsequent measurements. Validation records from a different coefficient
vector, including old adaptive validation, are never imported as certificates.

The original physical and forecast limits are unchanged. A slight upper-bound
excursion may be projected inside the existing heating-lift bound only within
two estimated standard deviations at both observed outdoor endpoints. The
learner itself is not modified and the candidate still has to qualify from
new observations. A substantially implausible fit is not promoted.

The first promotion requires independently qualified short-horizon evidence
(at least four leads, including the existing heat and off coverage and
12 independent windows), and applicable electricity qualification. With a
healthy active model, replacing it additionally requires at least 48 paired
quarter observations including at least 4 heating and 12 cooling samples,
10% lower overall one-step RMSE, no material degradation in either regime or
the one-hour RMSE, and no loss of qualified horizon. These are conservative
engineering starting values, not field-optimized thresholds. A previous model
can regain authority only if its own evidence is still qualified. Missing,
stale or invalid observations, out-of-domain weather and changed equipment
or meter binding remain reasons to withhold control. No forced learning heat
or relaxation of safety/comfort constraints is introduced.

Fixed snapshots and their matching validation are stored atomically in separate
identity- and reset-epoch-bound files. An unsuccessful save prevents promotion.
The old adaptive checkpoint format remains unchanged. Paired comparisons are
restarted after reboot; fixed snapshots keep their own valid certificates.
The dashboard reports learner and control-model state separately.

Migration from firmware without fixed-model authority preserves the adaptive
observations but cannot claim an already validated fixed champion. The
controller uses its existing fallback until a fixed model earns independent
qualification; qualification time depends on actual heat/off cycles and data.
Native simulations are not proof of ESP32 resource behavior, OTA recovery or
field savings. Those require separate bench and physical acceptance.
