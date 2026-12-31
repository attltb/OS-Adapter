/* cpu_pin.h — §vcpu-pin: vCPU 스레드에 코어 하나 (정본 `cpu_pin.c` 머리말). */
#ifndef HOST_CPU_PIN_H
#define HOST_CPU_PIN_H
void host_vcpu_pin_start(void);    /* vCPU 스레드(메인)에서, `vcpu_session` 직전 */
void host_vcpu_pin_release(void);  /* exec 앞 — 원래 코어 지정으로 */
/* 스레드 tid (0 = 부른 스레드) 를 «vCPU 가 아닌» 코어로 — 핀이 꺼져 있으면 아무것도 안 한다.
 * vCPU 스레드가 만든 스레드는 그 한 코어를 물려받으므로, 그 길로 생기는 일꾼이 스스로 부른다. */
void host_pin_to_others(int tid);
/* §multi-cores — the calling thread stays off the narrow set of a machine in the back (sound · the timer wheel). */
void host_pin_keep_wide(void);
/* §multi-cores — the front machine changed: look now, not at the next second. */
void host_pin_nudge(void);
/* The rule both systems use, once a second.  cores = how many physical cores no machine's virtual CPU has.
 * PIN_BACK: this machine keeps to its own core for now.  PIN_FRONT: it is the one they make room for. */
enum { PIN_EQUAL, PIN_BACK, PIN_FRONT };
int  host_cores(void);             /* the processor cores (not threads) this program may use */
int  host_pin_share(int cores, unsigned load);
#endif
