// safety.h — Supervisor de seguridad del firmware PAROL6 (rama estop-react).
//
// Módulo SIN dependencias de Arduino/STM32: lógica pura (estado + entradas ->
// salidas + estado'). Se prueba en el host con g++ (test/run_tests.sh) y la
// pegue en main.cpp se limita a leer pines/ADC/SPI y aplicar la decisión.
//
// Semántica (ficha D-H23-118 / nota nora-20270101t2130 §9-§10):
//  - Cualquier apertura del lazo de seta (PB14) -> parada + disabled = 1
//    (traba). Sólo la orden ENABLE (101) la limpia, y sólo con el lazo cerrado
//    y estable (>= ESTOP_CLOSE_DEBOUNCE_MS).
//  - Tras una seta, JOG (123) y GO2POSITION (156) quedan trabados hasta un
//    re-home completo (todos los ejes homed). HOME (100) sí se acepta: es el
//    camino para salir de la traba. El firmware nunca marca homed por su cuenta.
//  - Arranque siempre con disabled = 1 (ENABLE explícito obligatorio).
//  - Watchdog de comms: > ESTOP_COMMS_WATCHDOG_MS sin trama del PC durante
//    movimiento -> parada + disabled = 1.
//  - LIMIT durante JOG/GO2POSITION/RESCUE -> parada + disabled = 1.
//  - Prealarma térmica (otpw) y sobretemperatura (ot) de los TMC5160.
//  - 24V_MOT ausente con el lazo cerrado -> bloqueo (contacto que no abre /
//    lazo en corto). Apertura < ESTOP_GLITCH_MS -> código de lazo intermitente.
//  - Parada: rampa <= ESTOP_RAMP_MS por defecto o instantánea
//    (ESTOP_STOP_MODE). Decide P-BSC-4 en banco.
//  - Modo rescate (160): un eje cada vez, tope de velocidad, corte por LIMIT,
//    sin exigir re-home, nunca dispara homing.
//  - La seta manda: si el lazo se abre con otra traba puesta o en plena rampa,
//    la causa pasa a 101 y la traba de re-home se activa igualmente. El código
//    107 (intermitente) sólo se deriva de una apertura cuyo código era 101.
//  - Opcode desconocido -> v = 0 (fail-safe), sin traba.

#ifndef PAROL6_SAFETY_H
#define PAROL6_SAFETY_H

#include <stdint.h>

#define ESTOP_JOINTS 6

// Configuración (constantes de compilación; ajustables en banco)
#ifndef ESTOP_COMMS_WATCHDOG_MS
#define ESTOP_COMMS_WATCHDOG_MS 500u
#endif
#ifndef ESTOP_CLOSE_DEBOUNCE_MS
#define ESTOP_CLOSE_DEBOUNCE_MS 50u
#endif
#ifndef ESTOP_RAMP_MS
#define ESTOP_RAMP_MS 100u
#endif
#ifndef ESTOP_GLITCH_MS
#define ESTOP_GLITCH_MS 50u
#endif
#ifndef ESTOP_NO_DRIVE_CONFIRM_MS
#define ESTOP_NO_DRIVE_CONFIRM_MS 500u
#endif
#ifndef ESTOP_VBUS_MIN_MV
#define ESTOP_VBUS_MIN_MV 18000u
#endif
#ifndef ESTOP_RESCUE_MAX_SPEED
#define ESTOP_RESCUE_MAX_SPEED 1000
#endif
// 0 = parada controlada con rampa (<= ESTOP_RAMP_MS) · 1 = parada instantánea
#ifndef ESTOP_STOP_MODE
#define ESTOP_STOP_MODE 0
#endif

namespace parol6 {

// OpCodes del protocolo (byte 36 de la trama). Sólo los que usa el supervisor.
enum Command : uint8_t {
  CMD_HOME = 100,
  CMD_ENABLE = 101,
  CMD_DISABLE = 102,
  CMD_CLEAR_ERROR = 103,
  CMD_JOG = 123,
  CMD_GO2POSITION = 156,
  CMD_RESCUE = 160,
  CMD_IDLE = 255
};

// Código de causa de parada / estado de seguridad. Se informa en el byte 42 de
// la respuesta (campo "timeout_error" del protocolo; la API oficial lo ignora).
// 100 conserva el valor histórico "sin error" para no cambiar la trama en reposo.
enum FaultCode : uint8_t {
  FAULT_NONE = 100,
  FAULT_ESTOP_LOOP_OPEN = 101,       // lazo de seta abierto
  FAULT_COMMS_WATCHDOG = 102,        // > 500 ms sin trama del PC en movimiento
  FAULT_LIMIT_IN_JOG = 103,          // LIMIT pisado en JOG/GO2POSITION/RESCUE
  FAULT_DRIVER_OVERTEMP = 104,       // TMC5160 en OT (corte por temperatura)
  FAULT_LOOP_CLOSED_NO_DRIVE = 105,  // lazo cerrado pero 24V_MOT ausente
  FAULT_RESCUE_ACTIVE = 106,         // modo rescate en curso
  FAULT_LOOP_GLITCH = 107            // apertura < 50 ms: lazo intermitente
};

// Dirección hacia el final de carrera de cada eje (signo de la velocidad de
// homing hacia el LIMIT en motor_init.cpp): J1..J6.
extern const int8_t LIMIT_DIRECTION[ESTOP_JOINTS];

struct SafetyInput {
  uint32_t now_ms;                    // HAL_GetTick()
  bool loop_closed;                   // digitalRead(ESTOP) == nivel cerrado
  bool frame_received;                // trama válida del PC en esta vuelta
  uint8_t command;                    // OpCode de la última trama (persistente)
  int32_t desired_speed[ESTOP_JOINTS];  // lo que pide la orden en esta vuelta
  int32_t current_speed[ESTOP_JOINTS];  // velocidad actual de los steppers
  bool limit_hit[ESTOP_JOINTS];       // LIMIT al nivel de disparo
  bool all_homed;                     // todos los Joint[i].homed == 1
  bool any_overtemp;                  // algún TMC5160 con ot()
  bool any_prewarn;                   // algún TMC5160 con otpw()
  uint16_t vbus_mv;                   // BUS_voltage()
};

struct SafetyOutput {
  bool disabled;                      // -> PAROL6.disabled (órdenes rechazadas)
  bool needs_home;                    // traba post-seta: falta re-home
  bool home_allowed;                  // HOME (100) aceptado
  bool run_jog;                       // JOG/GO2POSITION aceptado
  bool run_rescue;                    // RESCUE (160) aceptado
  bool ramping;                       // parada controlada en curso
  bool prewarn;                       // prealarma térmica (bit 7 del byte IO)
  bool no_drive;                      // 24V_MOT ausente confirmado
  bool enable_accepted;               // ENABLE (101) aceptado en esta vuelta
  bool clear_homed;                   // pulso: la pegue pone Joint[i].homed = 0 en los 6 ejes
  FaultCode fault;                    // byte 42 de la respuesta
  int32_t applied_speed[ESTOP_JOINTS];  // velocidad a aplicar a los steppers
};

struct SafetyState {
  bool disabled;
  bool needs_home;
  bool home_clear_armed;   // ha empezado un homing DESPUÉS de la traba (all_homed pasó a false)
  bool stop_complete;      // el supervisor ya ordenó v = 0: no se re-arranca la rampa
  bool clear_homed_pending;  // hay que retirar `homed` (una vuelta)
  bool no_drive_timing;      // se está cronometrando la caída del 24 V
  bool ramping;
  bool no_drive;
  FaultCode fault;
  int32_t applied_speed[ESTOP_JOINTS];
  int32_t ramp_from[ESTOP_JOINTS];
  uint32_t ramp_t0_ms;
  uint32_t last_frame_ms;
  bool loop_was_closed;
  uint32_t loop_closed_since_ms;
  uint32_t loop_open_since_ms;
  uint32_t no_drive_since_ms;
  uint32_t open_count;
  uint32_t last_open_ms;
};

// Pone el supervisor en el estado de arranque: disabled = 1, sin traba de
// re-home, applied_speed = 0.
void safety_init(SafetyState *st);

// Una vuelta del supervisor. Entradas -> salidas (y estado interno actualizado).
void safety_update(SafetyState *st, const SafetyInput *in, SafetyOutput *out);

// Bytes de la respuesta que dependen del supervisor:
//   io_ok[3] = {traba limpia, re-home al día, sin prealarma} (1 = OK; conserva el
//   valor 1,1,1 de reposo del firmware original en los bits 5..7 del byte IO).
void safety_pack(const SafetyState *st, const SafetyInput *in, uint8_t *io_ok3);

}  // namespace parol6

#endif  // PAROL6_SAFETY_H
