// test_safety.cpp — tests del supervisor de seguridad PAROL6 (host, g++).
// Cada test fija un punto de la ficha D-H23-118 (§9-§10 de la nota de encaje).
// Ejecutar con: bash test/run_tests.sh
#include "safety.h"

#include <stdio.h>

using namespace parol6;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond)                                                            \
  do {                                                                         \
    if (cond) {                                                                \
      g_pass++;                                                                \
    } else {                                                                   \
      g_fail++;                                                                \
      printf("  FALLA %s:%d  %s\n", __FILE__, __LINE__, #cond);                \
    }                                                                          \
  } while (0)
#define TEST(name) static void name(void)
#define RUN(name)                                                              \
  do {                                                                         \
    printf("TEST %s\n", #name);                                                \
    name();                                                                    \
  } while (0)

// ---------- helpers -------------------------------------------------------
static SafetyState st;
static SafetyInput in;
static SafetyOutput out;

// Escenario base: lazo cerrado, 24 V presentes, robot homed, sin trama,
// velocidades 0. `closed_for_ms` = tiempo que lleva el lazo cerrado.
static void fresh(uint32_t now, uint32_t closed_for_ms = 100) {
  safety_init(&st);
  in = SafetyInput();
  in.now_ms = now;
  in.loop_closed = true;
  in.frame_received = false;
  in.command = CMD_IDLE;
  in.all_homed = true;
  in.vbus_mv = 24000;
  out = SafetyOutput();
  // Una vuelta con el lazo cerrado fija loop_closed_since_ms
  in.now_ms = now - closed_for_ms;
  safety_update(&st, &in, &out);
  in.now_ms = now;
}

static void tick(uint32_t now, bool frame, uint8_t cmd) {
  in.now_ms = now;
  in.frame_received = frame;
  in.command = cmd;
  safety_update(&st, &in, &out);
  // La pegue aplica applied_speed a los steppers: la velocidad "actual" del
  // siguiente ciclo es la que el supervisor acaba de decidir.
  for (int i = 0; i < ESTOP_JOINTS; i++) in.current_speed[i] = out.applied_speed[i];
}

// Parado de verdad: sin rampa en curso y todas las velocidades a 0.
static bool stopped() {
  for (int i = 0; i < ESTOP_JOINTS; i++)
    if (out.applied_speed[i] != 0) return false;
  return !out.ramping;
}

// Arranque + ENABLE explícito con el lazo cerrado y estable.
static void armed(uint32_t now = 1000) {
  fresh(now);
  tick(now, true, CMD_ENABLE);
  CHECK(!out.disabled);
}

// ---------- O1 · cualquier apertura del lazo -> parada + traba ----------
TEST(test_open_loop_stops_and_latches) {
  armed();
  in.desired_speed[0] = 2000;
  tick(1100, true, CMD_JOG);
  CHECK(out.run_jog);
  CHECK(out.applied_speed[0] == 2000);
  // Se abre el lazo: parada, disabled = 1, causa = lazo abierto
  in.loop_closed = false;
  in.desired_speed[0] = 0;
  tick(1101, false, CMD_IDLE);
  CHECK(!out.run_jog);
  CHECK(out.disabled);
  CHECK(out.fault == FAULT_ESTOP_LOOP_OPEN);
  // Con la rampa por defecto la parada dura <= 100 ms; instantánea si se elige
  tick(1101 + ESTOP_RAMP_MS + 1, false, CMD_IDLE);
  CHECK(stopped());
  // Mientras sigue abierto: toda orden de movimiento se rechaza
  in.desired_speed[0] = 2000;
  tick(1200, true, CMD_JOG);
  CHECK(!out.run_jog);
  tick(1300, true, CMD_GO2POSITION);
  CHECK(!out.run_jog);
  tick(1400, true, CMD_HOME);
  CHECK(!out.home_allowed);
  tick(1450, true, CMD_RESCUE);
  CHECK(!out.run_rescue);
  // ENABLE con el lazo abierto NO limpia la traba
  tick(1500, true, CMD_ENABLE);
  CHECK(out.disabled);
  CHECK(!out.enable_accepted);
}

// ---------- O2 · rearme: sólo ENABLE con lazo cerrado y estable ----------
TEST(test_rearm_only_enable_with_loop_stable) {
  armed();
  in.loop_closed = false;
  tick(1100, false, CMD_IDLE);
  CHECK(out.disabled);
  // Vuelve a cerrar: aún no estable (< 50 ms) -> ENABLE rechazado
  in.loop_closed = true;
  tick(1110, true, CMD_ENABLE);
  CHECK(out.disabled);
  CHECK(!out.enable_accepted);
  // Estable (>= 50 ms): ENABLE aceptado, disabled = 0
  tick(1160, false, CMD_IDLE);
  tick(1161, true, CMD_ENABLE);
  CHECK(out.enable_accepted);
  CHECK(!out.disabled);
  CHECK(out.fault == FAULT_NONE);
}

// ---------- O2b · tras la seta, re-home completo y obligatorio ----------
TEST(test_post_estop_requires_full_rehome) {
  armed();
  in.loop_closed = false;
  tick(1100, false, CMD_IDLE);
  in.loop_closed = true;                 // cierra: aún no es estable
  tick(1200, false, CMD_IDLE);
  CHECK(out.disabled);
  tick(1260, true, CMD_ENABLE);         // estable (60 ms): rearme aceptado
  CHECK(!out.disabled);
  CHECK(out.needs_home);                // ...pero falta el re-home
  tick(1300, true, CMD_JOG);
  CHECK(!out.run_jog);
  tick(1400, true, CMD_GO2POSITION);
  CHECK(!out.run_jog);
  CHECK(out.home_allowed);              // HOME sí se acepta
  // Homing parcial (3 de 6): la traba sigue
  in.all_homed = false;
  tick(1500, false, CMD_IDLE);
  CHECK(out.needs_home);
  // Re-home completo: la traba cae y JOG vuelve a funcionar
  in.all_homed = true;
  tick(1600, false, CMD_IDLE);
  CHECK(!out.needs_home);
  tick(1700, true, CMD_JOG);
  CHECK(out.run_jog);
  // El firmware no finge el homing: sin seta no hay traba y nada la "crea"
  CHECK(out.needs_home == false);
}

// ---------- O4 · arranque con disabled = 1 y DISABLE no se deshace solo ----------
TEST(test_boot_disabled_until_enable) {
  fresh(1000);
  CHECK(st.disabled);                   // estado inicial
  tick(1000, true, CMD_JOG);
  CHECK(!out.run_jog);
  CHECK(out.disabled);
  tick(1100, true, CMD_HOME);
  CHECK(!out.home_allowed);
  tick(1200, true, CMD_ENABLE);         // ENABLE explícito -> arranca
  CHECK(out.enable_accepted);
  CHECK(!out.disabled);
  tick(1300, true, CMD_DISABLE);
  CHECK(out.disabled);
  tick(1400, false, CMD_IDLE);
  CHECK(out.disabled);                  // DISABLE persiste sin nueva orden
  tick(1500, true, CMD_JOG);            // y JOG no lo deshace
  CHECK(!out.run_jog);
  CHECK(out.disabled);
}

// ---------- O3 · watchdog de comms: > 500 ms sin trama en movimiento --------
TEST(test_comms_watchdog_stops_motion) {
  armed();
  in.desired_speed[0] = 2000;
  tick(1100, true, CMD_JOG);          // última trama a 1100
  CHECK(out.run_jog);
  tick(1400, false, CMD_JOG);         // 300 ms sin trama: sigue (tramas a ritmo)
  CHECK(!out.disabled);
  CHECK(out.applied_speed[0] == 2000);
  tick(1601, false, CMD_JOG);         // 501 ms sin trama moviéndose: parada
  CHECK(!out.run_jog);
  CHECK(out.disabled);
  CHECK(out.fault == FAULT_COMMS_WATCHDOG);
  CHECK(!out.needs_home);             // la posición no se pierde: no exige re-home
  tick(1601 + ESTOP_RAMP_MS + 1, false, CMD_JOG);  // parada completa (rampa o instantánea)
  CHECK(stopped());
  tick(1700, true, CMD_JOG);          // JOG no rearma
  CHECK(out.disabled);
  CHECK(!out.run_jog);
  tick(1800, true, CMD_ENABLE);       // sólo ENABLE
  CHECK(!out.disabled);
}

TEST(test_watchdog_ignores_silence_when_idle) {
  armed();
  tick(5000, false, CMD_IDLE);        // 4 s sin trama, pero parado
  CHECK(!out.disabled);
  CHECK(out.fault == FAULT_NONE);
}

// ---------- O5 · LIMIT durante JOG -> corte y traba ------------------------
TEST(test_limit_switch_cuts_jog) {
  armed();
  in.desired_speed[3] = 1000;         // J4: LIMIT en dirección +
  in.limit_hit[3] = true;
  tick(1100, true, CMD_JOG);          // pisa el LIMIT yendo hacia él
  CHECK(!out.run_jog);
  CHECK(out.disabled);
  CHECK(out.fault == FAULT_LIMIT_IN_JOG);
  CHECK(stopped());
  tick(1200, true, CMD_ENABLE);
  CHECK(!out.disabled);
  in.desired_speed[3] = -1000;        // alejándose del LIMIT: sí
  tick(1300, true, CMD_JOG);
  CHECK(out.run_jog);
  CHECK(out.applied_speed[3] == -1000);
  in.desired_speed[0] = 2000;         // otro eje sin LIMIT pisado: no le afecta
  tick(1400, true, CMD_JOG);
  CHECK(out.run_jog);
  CHECK(out.applied_speed[0] == 2000);
  // GO2POSITION respeta el mismo límite
  tick(1500, true, CMD_GO2POSITION);
  CHECK(out.run_jog);
  in.desired_speed[3] = 500;
  tick(1600, true, CMD_GO2POSITION);
  CHECK(!out.run_jog);
  CHECK(out.fault == FAULT_LIMIT_IN_JOG);
}

// ---------- O7 · parada: rampa <= 100 ms por defecto, instantánea opcional --
TEST(test_stop_ramp_or_instant) {
  armed();
  in.desired_speed[0] = 2000;
  tick(1100, true, CMD_JOG);
  CHECK(out.applied_speed[0] == 2000);
  in.loop_closed = false;             // seta a 1101 con J1 a 2000 pasos/s
  tick(1101, false, CMD_IDLE);
  CHECK(out.disabled);
  CHECK(!out.run_jog);
#if ESTOP_STOP_MODE == 0
  CHECK(out.ramping);
  CHECK(out.applied_speed[0] == 2000);   // la rampa arranca de la velocidad actual
  tick(1151, false, CMD_IDLE);           // 50 ms: mitad
  CHECK(out.ramping);
  CHECK(out.applied_speed[0] == 1000);
  // ENABLE en plena rampa (lazo ya cerrado y estable) NO se acepta
  in.loop_closed = true;
  tick(1105, false, CMD_IDLE);
  tick(1156, true, CMD_ENABLE);
  CHECK(!out.enable_accepted);
  CHECK(out.ramping);
  tick(1200, false, CMD_IDLE);           // 99 ms
  CHECK(out.applied_speed[0] > 0);
  tick(1201, false, CMD_IDLE);           // 100 ms: v = 0
  CHECK(!out.ramping);
  CHECK(out.applied_speed[0] == 0);
  CHECK(stopped());
#else
  CHECK(!out.ramping);
  CHECK(out.applied_speed[0] == 0);
  CHECK(stopped());
#endif
}

// ---------- O8 · térmica TMC5160: prealarma por SPI, OT para ---------------
TEST(test_thermal_prewarn_and_overtemp) {
  armed();
  in.any_prewarn = true;
  tick(1100, false, CMD_IDLE);
  CHECK(out.prewarn);
  CHECK(!out.disabled);
  CHECK(out.fault == FAULT_NONE);
  in.any_prewarn = false;
  in.any_overtemp = true;
  tick(1200, false, CMD_IDLE);
  CHECK(out.disabled);
  CHECK(out.fault == FAULT_DRIVER_OVERTEMP);
  tick(1300, true, CMD_ENABLE);        // con el driver todavía en OT: no rearma
  CHECK(out.disabled);
  in.any_overtemp = false;
  tick(1400, true, CMD_ENABLE);
  CHECK(!out.disabled);
  CHECK(out.fault == FAULT_NONE);
}

// ---------- O9 · 24V_MOT caído con el lazo cerrado + lazo intermitente ------
TEST(test_loop_closed_without_drive_blocks) {
  armed();
  in.vbus_mv = 12000;
  tick(1100, false, CMD_IDLE);
  CHECK(!out.no_drive);                // aún sin confirmar
  CHECK(!out.disabled);
  tick(1601, false, CMD_IDLE);         // 500 ms confirmados
  CHECK(out.no_drive);
  CHECK(out.disabled);
  CHECK(out.fault == FAULT_LOOP_CLOSED_NO_DRIVE);
  CHECK(out.needs_home);               // sin tensión se puede perder la posición
  tick(1700, true, CMD_ENABLE);        // sin 24 V no rearma
  CHECK(out.disabled);
  in.vbus_mv = 24000;
  tick(1800, false, CMD_IDLE);
  CHECK(!out.no_drive);
  tick(1900, true, CMD_ENABLE);
  CHECK(!out.disabled);
  CHECK(out.fault == FAULT_NONE);
}

TEST(test_short_opening_is_flagged_intermittent) {
  armed();
  in.loop_closed = false;
  tick(1100, false, CMD_IDLE);
  CHECK(out.fault == FAULT_ESTOP_LOOP_OPEN);
  in.loop_closed = true;
  tick(1130, false, CMD_IDLE);         // apertura de 30 ms: contacto que no conduce
  CHECK(out.fault == FAULT_LOOP_GLITCH);
  CHECK(out.disabled);                 // paró igualmente y sigue trabado
  CHECK(st.last_open_ms == 30);
}

TEST(test_long_press_is_a_real_estop) {
  armed();
  in.loop_closed = false;
  tick(1100, false, CMD_IDLE);
  in.loop_closed = true;
  tick(1500, false, CMD_IDLE);         // 400 ms: seta de verdad
  CHECK(out.fault == FAULT_ESTOP_LOOP_OPEN);
  CHECK(st.open_count == 1);
}

// ---------- O10 · modo rescate: un eje, tope, corte por LIMIT, sin re-home --
TEST(test_rescue_mode) {
  armed();
  in.loop_closed = false;
  tick(1100, false, CMD_IDLE);
  in.loop_closed = true;
  tick(1200, false, CMD_IDLE);
  tick(1260, true, CMD_ENABLE);        // rearmado pero sin re-home
  CHECK(!out.disabled);
  CHECK(out.needs_home);
  in.desired_speed[2] = 6000;          // un eje; pide 6000
  tick(1300, true, CMD_RESCUE);
  CHECK(out.run_rescue);
  CHECK(out.applied_speed[2] == ESTOP_RESCUE_MAX_SPEED);
  CHECK(out.applied_speed[2] < 6000);  // tope de velocidad
  CHECK(out.fault == FAULT_RESCUE_ACTIVE);
  CHECK(out.needs_home);               // el rescate NO quita la traba
  CHECK(!out.home_allowed);            // en rescate no se homea: nadie atrapado se re-hominea
  // Dos ejes a la vez: rechazado
  in.desired_speed[2] = 500;
  in.desired_speed[4] = 1000;
  tick(1400, true, CMD_RESCUE);
  CHECK(!out.run_rescue);
  CHECK(stopped());
  // LIMIT en la dirección de marcha: corte y traba
  in.desired_speed[2] = 0;
  in.desired_speed[4] = -1000;         // J5: LIMIT en dirección -
  in.limit_hit[4] = true;
  tick(1500, true, CMD_RESCUE);
  CHECK(!out.run_rescue);
  CHECK(out.disabled);
  CHECK(out.fault == FAULT_LIMIT_IN_JOG);
  // Sin ENABLE no hay rescate
  in.limit_hit[4] = false;
  in.desired_speed[4] = 1000;
  tick(1600, true, CMD_RESCUE);
  CHECK(!out.run_rescue);
}

// ---------- bytes de respuesta ------------------------------------------------
TEST(test_pack_preserves_idle_bits) {
  armed();
  tick(1100, false, CMD_IDLE);
  uint8_t b[3];
  safety_pack(&st, &in, b);
  CHECK(b[0] == 1 && b[1] == 1 && b[2] == 1);   // reposo = 1,1,1 como el firmware original
  in.loop_closed = false;
  tick(1200, false, CMD_IDLE);
  safety_pack(&st, &in, b);
  CHECK(b[0] == 0);                                // traba activa
  CHECK(b[1] == 0);                                // falta re-home
}

// ---------- R1 · la seta manda sobre cualquier otra traba y sobre la rampa ------
TEST(test_estop_during_ramp_keeps_rehome) {
  armed();
  in.desired_speed[0] = 2000;
  tick(1100, true, CMD_JOG);
  tick(1601, false, CMD_JOG);          // watchdog: parada (rampa en modo 0)
  CHECK(out.fault == FAULT_COMMS_WATCHDOG);
  in.loop_closed = false;              // seta en plena parada / traba
  tick(1610, false, CMD_IDLE);
  CHECK(out.disabled);
  CHECK(out.fault == FAULT_ESTOP_LOOP_OPEN);   // la seta es la causa dominante
  CHECK(out.needs_home);                        // y exige re-home
  CHECK(out.clear_homed);
  CHECK(st.open_count == 1);
  // Rearme tras cerrar y estabilizar: JOG sigue trabado hasta re-home
  in.loop_closed = true;
  tick(1700, false, CMD_IDLE);
  tick(1800, true, CMD_ENABLE);
  CHECK(!out.disabled);
  CHECK(!out.clear_homed);                      // el pulso es de una sola vuelta
  tick(1900, true, CMD_JOG);
  CHECK(!out.run_jog);
  CHECK(out.needs_home);
}

TEST(test_estop_over_prior_limit_latch) {
  armed();
  in.desired_speed[3] = 1000;
  in.limit_hit[3] = true;
  tick(1100, true, CMD_JOG);           // LIMIT de J4: traba 103
  CHECK(out.fault == FAULT_LIMIT_IN_JOG);
  CHECK(!out.needs_home);
  in.loop_closed = false;              // el operador pisa la seta
  tick(1200, false, CMD_IDLE);
  CHECK(out.fault == FAULT_ESTOP_LOOP_OPEN);
  CHECK(out.needs_home);               // ya hace falta re-home
  in.loop_closed = true;
  tick(1500, false, CMD_IDLE);         // 300 ms: seta de verdad (no glitch)
  tick(1560, true, CMD_ENABLE);
  tick(1600, true, CMD_JOG);
  CHECK(!out.run_jog);                 // sin re-home no hay JOG
}

TEST(test_no_drive_during_ramp_keeps_rehome) {
  armed();
  in.desired_speed[0] = 2000;
  tick(1100, true, CMD_JOG);
  in.loop_closed = false;
  tick(1101, false, CMD_IDLE);         // seta -> rampa (modo 0) o instantánea
  in.loop_closed = true;
  in.vbus_mv = 0;                      // y además se cae el 24V_MOT
  tick(1700, false, CMD_IDLE);
  tick(2201, false, CMD_IDLE);         // 500 ms confirmados
  CHECK(out.no_drive);
  CHECK(out.needs_home);
  CHECK(out.disabled);
}

// ---------- R2 · LIMIT: se corta cada vuelta, aunque no lleguen tramas ---------
TEST(test_limit_cuts_without_frames) {
  armed();
  in.desired_speed[3] = 1000;          // J4 hacia su LIMIT
  tick(1100, true, CMD_JOG);           // última trama a 1100
  CHECK(out.run_jog);
  in.limit_hit[3] = true;              // pisa el LIMIT a 1105; el PC deja de enviar
  tick(1105, false, CMD_JOG);
  CHECK(!out.run_jog);
  CHECK(out.disabled);
  CHECK(out.fault == FAULT_LIMIT_IN_JOG);        // corte en la 1.ª vuelta, no a los 500 ms
  tick(1105 + ESTOP_RAMP_MS + 1, false, CMD_IDLE);  // parada completa (rampa o instantánea)
  CHECK(stopped());
  // Un LIMIT pisado sin velocidad aplicada (p. ej. en reposo) no dispara nada
  fresh(1000);
  tick(1000, true, CMD_ENABLE);
  in.limit_hit[0] = true;
  tick(1100, false, CMD_IDLE);
  CHECK(!out.disabled);
  CHECK(out.fault == FAULT_NONE);
}

// ---------- R3 · opcode desconocido: fail-safe (v = 0) -------------------------
TEST(test_unknown_opcode_stops) {
  armed();
  in.desired_speed[0] = 2000;
  tick(1100, true, CMD_JOG);
  CHECK(out.applied_speed[0] == 2000);
  tick(1200, true, 42);                // opcode que el supervisor no conoce
  CHECK(!out.run_jog);
  CHECK(stopped());
  CHECK(!out.disabled);                // parada, no traba: ENABLE no hace falta
  CHECK(out.fault == FAULT_NONE);
  tick(1300, true, CMD_JOG);
  CHECK(out.run_jog);
}

// ---------- R4 · traba post-seta: el firmware retira `homed` a todos los ejes ---
TEST(test_estop_clears_homed_pulse) {
  armed();
  tick(1100, false, CMD_IDLE);
  CHECK(!out.clear_homed);
  in.loop_closed = false;
  tick(1200, false, CMD_IDLE);
  CHECK(out.clear_homed);              // una vuelta: la pegue pone Joint[i].homed = 0
  tick(1210, false, CMD_IDLE);
  CHECK(!out.clear_homed);
}

// ---------- byte IO: el rescate (106) no es traba -----------------------------
TEST(test_pack_rescue_is_not_a_latch) {
  armed();
  in.desired_speed[2] = 500;
  tick(1100, true, CMD_RESCUE);
  CHECK(out.fault == FAULT_RESCUE_ACTIVE);
  uint8_t b[3];
  safety_pack(&st, &in, b);
  CHECK(b[0] == 1);                    // sin traba
  CHECK(b[1] == 1);                    // re-home al día
}

int main() {
  RUN(test_open_loop_stops_and_latches);
  RUN(test_rearm_only_enable_with_loop_stable);
  RUN(test_post_estop_requires_full_rehome);
  RUN(test_boot_disabled_until_enable);
  RUN(test_comms_watchdog_stops_motion);
  RUN(test_watchdog_ignores_silence_when_idle);
  RUN(test_limit_switch_cuts_jog);
  RUN(test_stop_ramp_or_instant);
  RUN(test_thermal_prewarn_and_overtemp);
  RUN(test_loop_closed_without_drive_blocks);
  RUN(test_short_opening_is_flagged_intermittent);
  RUN(test_long_press_is_a_real_estop);
  RUN(test_rescue_mode);
  RUN(test_pack_preserves_idle_bits);
  RUN(test_estop_during_ramp_keeps_rehome);
  RUN(test_estop_over_prior_limit_latch);
  RUN(test_no_drive_during_ramp_keeps_rehome);
  RUN(test_limit_cuts_without_frames);
  RUN(test_unknown_opcode_stops);
  RUN(test_estop_clears_homed_pulse);
  RUN(test_pack_rescue_is_not_a_latch);
  printf("\n%d OK, %d FALLA  (ESTOP_STOP_MODE=%d)\n", g_pass, g_fail, ESTOP_STOP_MODE);
  return g_fail ? 1 : 0;
}
