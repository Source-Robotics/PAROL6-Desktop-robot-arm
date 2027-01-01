// safety.cpp — supervisor de seguridad PAROL6 (lógica pura, sin Arduino).
// Contracto y semántica en safety.h; tests en test/test_safety.cpp.
#include "safety.h"

namespace parol6 {

// Signo de la velocidad de homing hacia el final de carrera (motor_init.cpp).
const int8_t LIMIT_DIRECTION[ESTOP_JOINTS] = {-1, -1, -1, +1, -1, -1};

void safety_init(SafetyState *st) {
  st->disabled = true;        // arranque siempre con disabled = 1
  st->needs_home = false;
  st->home_clear_armed = false;
  st->stop_complete = true;
  st->clear_homed_pending = false;
  st->ramping = false;
  st->no_drive = false;
  st->no_drive_timing = false;
  st->fault = FAULT_NONE;
  for (int i = 0; i < ESTOP_JOINTS; i++) {
    st->applied_speed[i] = 0;
    st->ramp_from[i] = 0;
  }
  st->ramp_t0_ms = 0;
  st->last_frame_ms = 0;
  st->loop_was_closed = false;  // el primer flanco de cierre arranca el antirrebote
  st->loop_closed_since_ms = 0;
  st->loop_open_since_ms = 0;
  st->no_drive_since_ms = 0;
  st->open_count = 0;
  st->last_open_ms = 0;
}

static bool loop_stable(const SafetyState *st, const SafetyInput *in) {
  return in->loop_closed &&
         (in->now_ms - st->loop_closed_since_ms) >= ESTOP_CLOSE_DEBOUNCE_MS;
}

static bool moving(const SafetyInput *in) {
  for (int i = 0; i < ESTOP_JOINTS; i++)
    if (in->current_speed[i] != 0) return true;
  return false;
}

static void stop_now(SafetyState *st) {
  st->ramping = false;
  st->stop_complete = true;
  for (int i = 0; i < ESTOP_JOINTS; i++) st->applied_speed[i] = 0;
}

// El supervisor vuelve a permitir movimiento: una parada posterior ya puede rampar.
static void motion_granted(SafetyState *st) { st->stop_complete = false; }

// Parada por causa de seguridad. La 1.ª causa manda: si ya está trabado con
// una causa, no se sobreescribe; si está en rampa, la rampa sigue.
static void trip(SafetyState *st, const SafetyInput *in, FaultCode cause) {
  // La referencia de posición se pierde si el lazo se abre o falta la tensión
  // del motor. Esto se aplica SIEMPRE, aunque haya otra traba o una rampa en
  // curso, y la seta es la causa dominante (la rampa sigue su curso).
  if (cause == FAULT_ESTOP_LOOP_OPEN || cause == FAULT_LOOP_CLOSED_NO_DRIVE) {
    if (!st->needs_home) {         // pulso una sola vez por evento
      st->needs_home = true;
      st->clear_homed_pending = true;
    }
    st->home_clear_armed = false;
    if (cause == FAULT_ESTOP_LOOP_OPEN) st->fault = FAULT_ESTOP_LOOP_OPEN;
  }
  if (st->ramping) return;
  bool latched = st->disabled && st->fault != FAULT_NONE;
  if (!latched) st->fault = cause;
  st->disabled = true;
  (void)in;
#if ESTOP_STOP_MODE == 0
  // Parada controlada: rampa lineal hasta 0 en <= ESTOP_RAMP_MS desde la
  // velocidad actual. Si ya está parado (el supervisor ya ordenó v = 0 o nada
  // se mueve), nada que rampar.
  if (moving(in) && !st->stop_complete) {
    st->ramping = true;
    st->ramp_t0_ms = in->now_ms;
    for (int i = 0; i < ESTOP_JOINTS; i++) {
      st->ramp_from[i] = in->current_speed[i];
      st->applied_speed[i] = in->current_speed[i];
    }
    return;
  }
#endif
  stop_now(st);
}

// ¿Algún eje pide ir hacia su LIMIT con el LIMIT pisado? Devuelve el índice o -1.
static int limit_violation(const SafetyInput *in) {
  for (int i = 0; i < ESTOP_JOINTS; i++) {
    if (in->desired_speed[i] != 0 && in->limit_hit[i] &&
        ((in->desired_speed[i] > 0) == (LIMIT_DIRECTION[i] > 0)))
      return i;
  }
  return -1;
}

void safety_update(SafetyState *st, const SafetyInput *in, SafetyOutput *out) {
  // ---- 1. Lazo de seta: apertura = parada inmediata (sin antirrebote) ------
  if (!in->loop_closed) {
    if (st->loop_was_closed) {
      st->loop_open_since_ms = in->now_ms;
      st->open_count++;
    }
    st->loop_was_closed = false;
    trip(st, in, FAULT_ESTOP_LOOP_OPEN);
  } else {
    if (!st->loop_was_closed) {  // flanco de cierre (o primera vuelta tras el arranque)
      st->loop_closed_since_ms = in->now_ms;
      if (st->open_count > 0) {
        st->last_open_ms = in->now_ms - st->loop_open_since_ms;
        // Apertura cortísima: contacto que no conduce / cable en corto.
        if (st->fault == FAULT_ESTOP_LOOP_OPEN && st->last_open_ms < ESTOP_GLITCH_MS)
          st->fault = FAULT_LOOP_GLITCH;
      }
    }
    st->loop_was_closed = true;
  }

  // ---- 2. 24V_MOT ausente con el lazo cerrado -----------------------------
  if (in->loop_closed && in->vbus_mv < ESTOP_VBUS_MIN_MV) {
    if (!st->no_drive_timing) {
      st->no_drive_timing = true;
      st->no_drive_since_ms = in->now_ms;
    }
    if (in->now_ms - st->no_drive_since_ms >= ESTOP_NO_DRIVE_CONFIRM_MS) {
      st->no_drive = true;
      trip(st, in, FAULT_LOOP_CLOSED_NO_DRIVE);
    }
  } else {
    st->no_drive_timing = false;
    st->no_drive = false;
  }

  // ---- 3. Sobretemperatura de driver: parada y traba ---------------------
  if (in->any_overtemp) trip(st, in, FAULT_DRIVER_OVERTEMP);

  // ---- 4. Rampa de parada controlada --------------------------------------
  if (st->ramping) {
    uint32_t elapsed = in->now_ms - st->ramp_t0_ms;
    if (elapsed >= ESTOP_RAMP_MS) {
      stop_now(st);
    } else {
      for (int i = 0; i < ESTOP_JOINTS; i++)
        st->applied_speed[i] = (int32_t)((int64_t)st->ramp_from[i] *
                                         (ESTOP_RAMP_MS - elapsed) / ESTOP_RAMP_MS);
    }
  }

  // ---- 4b. LIMIT: corte cada vuelta, aunque no lleguen tramas --------------
  // (durante el homing applied_speed es 0: los pasos los da home_all())
  if (!st->ramping) {
    for (int i = 0; i < ESTOP_JOINTS; i++) {
      if (st->applied_speed[i] != 0 && in->limit_hit[i] &&
          ((st->applied_speed[i] > 0) == (LIMIT_DIRECTION[i] > 0))) {
        trip(st, in, FAULT_LIMIT_IN_JOG);
        break;
      }
    }
  }

  // ---- 5. Watchdog de comms: sin trama del PC durante movimiento ----------
  if (in->frame_received) st->last_frame_ms = in->now_ms;
  if (moving(in) && (in->now_ms - st->last_frame_ms) > ESTOP_COMMS_WATCHDOG_MS)
    trip(st, in, FAULT_COMMS_WATCHDOG);

  // ---- 6. Órdenes del PC (sólo con trama) ---------------------------------
  out->enable_accepted = false;
  out->clear_homed = st->clear_homed_pending;
  st->clear_homed_pending = false;
  if (in->frame_received && in->command == CMD_DISABLE) {
    st->disabled = true;  // orden, no causa: ENABLE la deshace
    if (!st->ramping) stop_now(st);  // la rampa de parada sigue su curso
  }
  if (in->frame_received && in->command == CMD_ENABLE) {
    // Rearme sólo con lazo cerrado y estable, parado, frío y con 24 V.
    if (!st->ramping && !st->no_drive && !in->any_overtemp && loop_stable(st, in)) {
      st->disabled = false;
      st->fault = FAULT_NONE;
      out->enable_accepted = true;
    }
  }

  // ---- 7. Movimiento ------------------------------------------------------
  bool ready = !st->disabled && in->loop_closed && !st->no_drive && !st->ramping;
  out->run_jog = false;
  out->run_rescue = false;
  if (in->frame_received && !st->ramping) {
    switch (in->command) {
      case CMD_JOG:
      case CMD_GO2POSITION:
        if (ready && !st->needs_home && limit_violation(in) < 0) {
          for (int i = 0; i < ESTOP_JOINTS; i++) st->applied_speed[i] = in->desired_speed[i];
          motion_granted(st);
          out->run_jog = true;
        } else if (ready && !st->needs_home) {
          trip(st, in, FAULT_LIMIT_IN_JOG);  // LIMIT pisado yendo hacia él
        } else {
          stop_now(st);  // trabado (falta re-home) o disabled: parado
        }
        break;
      case CMD_RESCUE: {
        int n = 0;
        for (int i = 0; i < ESTOP_JOINTS; i++)
          if (in->desired_speed[i] != 0) n++;
        if (ready && n == 1 && limit_violation(in) >= 0) {
          trip(st, in, FAULT_LIMIT_IN_JOG);
        } else if (ready && n == 1) {
          // Un eje cada vez, tope de velocidad, sin exigir re-home.
          for (int i = 0; i < ESTOP_JOINTS; i++) {
            int32_t v = in->desired_speed[i];
            if (v > ESTOP_RESCUE_MAX_SPEED) v = ESTOP_RESCUE_MAX_SPEED;
            if (v < -ESTOP_RESCUE_MAX_SPEED) v = -ESTOP_RESCUE_MAX_SPEED;
            st->applied_speed[i] = v;
          }
          motion_granted(st);
          st->fault = FAULT_RESCUE_ACTIVE;
          out->run_rescue = true;
        } else {
          stop_now(st);
          if (st->fault == FAULT_RESCUE_ACTIVE) st->fault = FAULT_NONE;
        }
        break;
      }
      case CMD_IDLE:
      case CMD_HOME:
      case CMD_CLEAR_ERROR:
      case CMD_ENABLE:
      case CMD_DISABLE:
        stop_now(st);  // homing y rampa mueven los steppers por su cuenta
        if (st->fault == FAULT_RESCUE_ACTIVE) st->fault = FAULT_NONE;
        break;
      default:
        stop_now(st);  // orden no comprendida: v = 0 (fail-safe)
        break;
    }
  }

  // ---- 8. Re-home completo y obligatorio tras la seta ---------------------
  // La traba sólo cae con un homing EMPEZADO DESPUÉS de la seta y terminado.
  if (!in->all_homed) st->home_clear_armed = true;
  else if (st->home_clear_armed) st->needs_home = false;

  // ---- 9. Salidas ---------------------------------------------------------
  out->home_allowed = ready && st->fault != FAULT_RESCUE_ACTIVE;
  if (out->home_allowed) motion_granted(st);  // homing mueve los steppers por su cuenta
  out->disabled = st->disabled;
  out->needs_home = st->needs_home;
  out->ramping = st->ramping;
  out->prewarn = in->any_prewarn;
  out->no_drive = st->no_drive;
  out->fault = st->fault;
  for (int i = 0; i < ESTOP_JOINTS; i++) out->applied_speed[i] = st->applied_speed[i];
}

void safety_pack(const SafetyState *st, const SafetyInput *in, uint8_t *io_ok3) {
  // 1 = OK (conserva el 1,1,1 de reposo del firmware original en bits 5..7)
  // Traba limpia: el rescate (106) es un estado, no una traba
  io_ok3[0] = ((st->fault == FAULT_NONE || st->fault == FAULT_RESCUE_ACTIVE) && !st->disabled) ? 1 : 0;
  io_ok3[1] = st->needs_home ? 0 : 1;                             // re-home al día
  io_ok3[2] = in->any_prewarn ? 0 : 1;                            // sin prealarma térmica
}

}  // namespace parol6
