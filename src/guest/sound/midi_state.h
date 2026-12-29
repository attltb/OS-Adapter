#ifndef GUEST_SOUND_MIDI_STATE_H
#define GUEST_SOUND_MIDI_STATE_H

#include <efi.h>

/*
 * midi_state.h — MIDI 와이어의 «채널 상태» 그림자.
 *
 * ★왜 필요한가.  `mpu401.c` 의 스냅샷 주석은 *"the MIDI output sink: it has no
 * state"* 라고 적어 두었는데, **그 문장이 버그였다.**  싱크 자체는 상태가 없어도
 * **와이어 너머**는 상태를 갖는다: 게스트는 곡 시작에 프로그램 체인지·뱅크·볼륨·
 * 팬을 한 번 보내고 그 뒤로는 노트만 흘린다.  그 «한 번» 이 스냅샷에 안 실리면
 * 로드한 기계는 **모든 채널이 기본 악기(프로그램 0)** 인 채로 노트를 받는다 —
 * 사용자 증상 그대로다.
 *
 * ★왜 장치 층인가.  이건 신스의 사정이 아니라 **게스트가 와이어에 써 넣은 것**,
 * 즉 기계 상태다.  싱크(fluidsynth / 없음 / 실제 MIDI 포트)가 무엇이든 스냅샷은
 * 같은 것을 실어야 하므로, 그림자는 sink 가 아니라 `mpu401_midi_out()` 이 지나는
 * 장치 층에 산다.  파서는 여기 하나뿐이다 — 신스 쪽 파서를 베끼지 않는다
 * ([[feedback_a_copy_of_the_machine_rots_silently]]).
 *
 * ★복원은 «바이트로» 한다.  저장된 상태를 신스 API 로 밀어 넣는 대신 프로그램
 * 체인지·CC·피치벤드를 **정상 출력 경로로 다시 흘린다**.  그러면 어떤 싱크든
 * 동작하고, 실기에서 시퀀서가 하는 «MIDI state dump» 와 같은 모양이 된다.
 *
 * 담는 것 (채널 16 개): 프로그램, 뱅크 MSB/LSB, 그리고 곡의 «소리» 를 정하는
 * 컨트롤러들.  담지 않는 것: 울리고 있는 노트(복원 시 All Notes Off 로 끄는 것이
 * 맞다 — 되살리면 영원히 울린다), 그리고 **SysEx**(GM/GS/XG 리셋·커스텀 음색).
 * SysEx 는 임의 길이라 별도 항목으로 남긴다.
 */

/* 복원 때 바이트를 내보낼 통로 (mpu401 이 자기 출력 함수를 준다). */
typedef void (*midi_state_emit_t)(UINT8 byte);

/* 게스트가 와이어로 보낸 바이트 하나.  실시간 바이트·SysEx·러닝 스테이터스를
 * 모두 처리한다.  ★호출 스레드는 게스트 쓰기 경로(vCPU) 하나여야 한다. */
void midi_state_feed(UINT8 b);

/* 리셋(칩 리셋 / 와이어 리셋) — 그림자도 기본값으로. */
void midi_state_reset(void);

/* 직렬화.  버퍼는 midi_state_bytes() 이상이어야 한다. */
UINT32 midi_state_bytes(void);
void   midi_state_save(void *buf);

/* 복원: 그림자를 채우고, `emit` 으로 **와이어에 다시 흘린다**.
 * 먼저 All Sound Off / All Notes Off 를 보내고(로드 순간 울리던 노트를 정리),
 * 그다음 뱅크→프로그램→컨트롤러→피치벤드 순서로 내보낸다(뱅크는 프로그램보다
 * 먼저여야 뱅크가 적용된다). */
void   midi_state_load(const void *buf, UINT32 size, midi_state_emit_t emit);

/* 스냅샷 모듈 등록 — mpu401_init 이 «칩 모듈 다음에» 부른다 (순서가 곧 복원 순서).
 * 와이어 상태를 칩 페이로드에 끼우지 않는 이유는 그 호출부 주석에 있다. */
void midi_state_snapshot_register(void);

/* 복원 때 바이트가 나가는 통로 (mpu401 이 제공: 그림자 갱신 + sink 로 전달). */
void midi_state_wire_emit(UINT8 b);

#endif /* GUEST_SOUND_MIDI_STATE_H */
