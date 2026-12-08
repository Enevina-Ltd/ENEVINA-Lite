# Enevina Lite: multi-pump closed-loop simulation

**HOST SIMULATION ONLY.** The simulator extends the existing
`cottage_closed_loop_cli` and `tests/cottage_closed_loop.hpp`. It links the
same production C++ identification, learning-trace replay, tariff/forecast
bridge, MPC planner/solver, arbiter and pure command policy as the firmware.
It never connects to or writes a real heat pump. Its physical plant and
capability grids are synthetic fixtures, **not manufacturer specifications**,
model-level certifications, physical readback, or verified field savings.

## Run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
build/cottage_closed_loop_cli --matrix matrix.json matrix.md
build/cottage_closed_loop_cli --strict-matrix matrix.json matrix.md
build/cottage_closed_loop_cli --trace cn105_maintenance__long_off_reheat mpc > trace.csv
build/cottage_closed_loop_cli --trace midea_v3__long_off_reheat mpc > trace-midea.csv
```

The existing CLI invocation and legacy single-plant tests remain available.
The twelve `cottage_multipump_simulation_0` through
`cottage_multipump_simulation_11` CTests collectively run the full matrix,
partitioned by scenario ordinal to keep Debug runs within the existing
300-second per-test timeout. Every scenario belongs to exactly one shard;
each shard still verifies catalogue coverage. For example,
`cottage_closed_loop_cli --matrix-shard 0 12 shard0.json shard0.md` runs the
first shard. The unsharded `--matrix` and `--strict-matrix` reports are
unchanged. The regression fails on
an unrepresented selectable air-to-air adapter, unsafe/unverified simulated
command, invalid setpoint, dwell violation, invalid learned-range plan,
MPC during declared unavailable inputs, nonfinite output, incomplete
evaluation, incorrect model restore, unequal initial room temperature, or
missing applied HEAT in a normal controlled profile. `--strict-matrix`
additionally exits nonzero if any case fails the economic/comfort/activity
acceptance criteria. A nonzero strict result is a finding, not a simulator
crash; do not lower thresholds to turn a report green.

## Matrix

Eleven synthetic control profiles cover the ten selectable control-capable
air-to-air adapter families: Mitsubishi Electric CN105 gateway and direct
UART, Midea V2 and V3, Gree LAN, Daikin legacy HTTP and S21, MHI WF-RAC, Haier
UART, Panasonic air-to-air UART and ECHONET Lite. A twelfth fixture checks
that Daikin DSIoT remains read-only. Water/ground-source research adapters
are not claimed to support this air-to-air MPC.

Each controlled profile runs six cases with three controllers (thermostat
without prices, Lite price control, and Lite MPC with real fallback):

- Normal weather and time-varying prices.
- A 60-hour mild period followed by renewed demand, beyond the 48-hour
  short learning journal (the authority replay archive retains up to 14 days). Constant background gain in the cottage, unobserved
  temporary internal gain in residential fixtures. No forced OFF commands.
- Negative total prices, morning/evening peaks and price shocks.
- Cold spell and observed defrost, including physically undersized
  combinations.
- Room-sensor, price, weather, pump-read and energy-meter gaps; unavailable
  command confirmation; model/validation checkpoint save/restore.
- Flat price signal.

The read-only fixture runs only the normal case, with a simulated native
thermostat and no Lite actuation. All controllers share the same 14-day
price-controlled warmup, deterministic noise and exogenous weather/prices.
They start the 4- or 5-day comparison without resetting the building or
injecting a trained identifier. The model learns prospectively from closed
quarters. The production ModelAuthority freezes, independently validates and
promotes a champion before MPC can act; the adaptive learner never commands
directly. The bounded validation archive is replayed after closed quarters.
The reboot case restores and verifies both the learner and frozen authority
roles, generation, revisions and freeze times.
Current weather forecast errors, grid quantization, start delays, residual
heat, different building heat capacities, heat loss and COP, native
thermostat modulation, and known defrost reduce the fit's advantages.
The synthetic incremental-meter case uses an explicitly supplied stable
baseline; it does not simulate real Shelly load separation.

## Interpretation and boundaries

JSON contains all three controllers, costs, approximate final-energy-adjusted
costs, actual simulated electricity, temperature extrema, degree-hours
outside common limits, estimated compressor-run starts and request starts,
MPC proposal/applied/HEAT/OFF/HOLD counts, longest OFF/idle and fallback
streaks, activity during and after the long mild episode, fallback reasons,
solver status/runtime, model samples, authority generation, checkpoint restore
and command gates.
The trace gives per-quarter room temperature, outdoor temperature, requested
mode/setpoint, price, energy, cost, data availability and model sample count.
A simulated applied decision means the requested mode/setpoint was obtained
or HOLD retained its state in the pure host model; it is not physical proof.

The strict gate rejects absolute simulated comfort violations beyond 0.5
degree-hours or 0.5 C, worse degree-hours than price control by more than
0.10 K*h, final-energy-adjusted costs higher by more than EUR 0.01, or no
applied MPC heating in normal/price/flat/mild cases. The mild case also needs
applied MPC heat after the episode; for CN105 it must actually stay OFF for
at least 48 hours and apply MPC during the mild episode. These thresholds
are explicit simulator engineering criteria, not legal or electrical safety
limits. The adjusted cost is an approximation using end temperature,
simulated heat capacity and COP, and mean evaluation price. A lower price
alone does not prove equal comfort, and a higher price with improved comfort
is identified separately. Extreme cold may make comfort physically
infeasible; that is reported, not silently counted as accepted.

This suite tests quarter-level decisions and the shared pure writer policy.
It does not emulate network packets, adapter-specific timing/ack queues,
pump firmware, actual compressor short-cycle counts, full ESP32 reboot,
minute-level timed actuation, or NVS/OTA power interruption. Existing
protocol/unit/OTA tests and physical bench tests are separate prerequisites.
Unavailable confirmation is modeled as loss of trustworthy state, not as
a packet-level rejected write. Cold/defrost/communication failures are
synthetic stress tests. Do not equate any test result with product
compatibility or release approval.

## Suomeksi

Simulaattori ajaa kaikkien ohjattavien ilmalämpöpumppusovittimien
synteettiset lämpömallit samalla MPC-ohjelmakoodilla kuin Lite. Se vertaa
termostaattia, hintaohjausta ja MPC:tä samoissa olosuhteissa. Testi ei
lähetä oikeille pumpuille komentoja. `--matrix` tarkistaa simulaation
turva- ja eheysominaisuudet sekä normaalitilan MPC:n toteutumisen;
`--strict-matrix` on taloudellinen ja lämpömukavuuden hyväksyntäportti.
JSON- ja Markdown-raportit erottelevat epäonnistumiset ja varatilat.
