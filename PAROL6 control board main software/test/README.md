# Tests del supervisor de seguridad (rama `estop-react`)

`src/safety.cpp` es la lógica de seguridad del firmware (seta, rearme, watchdog de
comms, LIMIT, parada, térmica, 24 V_MOT, modo rescate) **sin ninguna dependencia de
Arduino/STM32**: por eso se puede probar en el host con `g++` en milisegundos.

```bash
bash test/run_tests.sh        # desde la raíz del proyecto PlatformIO
```

Compila dos veces —parada con rampa (`ESTOP_STOP_MODE=0`, por defecto) y parada
instantánea (`ESTOP_STOP_MODE=1`)— con `-Wall -Wextra -Werror` y ejecuta
`test/test_safety.cpp`. Resultado esperado: `174 OK, 0 FALLA` y `167 OK, 0 FALLA`.

La pegue con el hardware está en `main.cpp` → `Safety_tick()`: lee pines/ADC/SPI,
rellena `parol6::SafetyInput`, llama a `safety_update()` y aplica `applied_speed`.

## Qué fija cada test (ficha D-H23-118, puntos 1-9)

| Test | Punto |
|---|---|
| `test_open_loop_stops_and_latches` | 1 · cualquier apertura → parada + `disabled = 1`; toda orden rechazada con el lazo abierto, también ENABLE |
| `test_rearm_only_enable_with_loop_stable` | 1 · rearme sólo con ENABLE y lazo cerrado y estable (≥ 50 ms) |
| `test_post_estop_requires_full_rehome` | 7 · tras la seta, JOG/GO2POSITION trabados hasta re-home completo; HOME se acepta; nadie finge `homed` |
| `test_boot_disabled_until_enable` | arranque con `disabled = 1`; DISABLE persiste hasta ENABLE |
| `test_comms_watchdog_stops_motion` / `..._when_idle` | 2 · > 500 ms sin trama moviéndose → parada trabada; en reposo no dispara |
| `test_limit_switch_cuts_jog` | 3 · LIMIT pisado yendo hacia él en JOG/GO2POSITION → parada trabada; alejándose sí |
| `test_stop_ramp_or_instant` | parada controlada ≤ 100 ms (por defecto) o instantánea (`ESTOP_STOP_MODE`) |
| `test_thermal_prewarn_and_overtemp` | 5 · prealarma por SPI sin parar; OT → parada trabada y sin rearme en caliente |
| `test_loop_closed_without_drive_blocks` | 8 · lazo cerrado con 24V_MOT ausente → bloqueo, sin rearme sin tensión |
| `test_short_opening_is_flagged_intermittent` / `..._long_press...` | 8 · apertura < 50 ms = lazo intermitente (código 107); seta de verdad = 101 |
| `test_rescue_mode` | 9 · un eje cada vez, tope de velocidad, corte por LIMIT, sin re-home, nunca homing |
| `test_pack_preserves_idle_bits` / `test_pack_rescue_is_not_a_latch` | bytes de respuesta: en reposo 1,1,1 como el firmware original; el rescate (106) no es traba |
| `test_estop_during_ramp_keeps_rehome`, `test_estop_over_prior_limit_latch`, `test_no_drive_during_ramp_keeps_rehome` | la seta manda: con otra traba puesta o en plena rampa, causa 101 y re-home obligatorio |
| `test_limit_cuts_without_frames` | 3 · el LIMIT se corta cada vuelta, aunque no lleguen tramas |
| `test_unknown_opcode_stops` | opcode no comprendido → v = 0 (fail-safe) |
| `test_estop_clears_homed_pulse` | la pegue retira `homed` a los 6 ejes: la API oficial verá «sin referenciar» y mandará HOME |

## Decisión sobre «el simulador del repo»

El repositorio **no tiene simulador** (sólo un simulador de LEAP en `Extras/`). Lo
que hay es este banco nativo del módulo independiente del hardware: misma lógica
que compila la placa (`src/safety.cpp` entra en el binario), ejecutada en el host.
