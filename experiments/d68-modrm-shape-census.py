# ModRM/SIB 조합 -> ea_shape_t 의 (bc, ic, hd, a32) 로의 사상 census.
# 규칙은 src/guest/cpu/x86/jit/jit.c:ea_shape_of 를 그대로 옮긴 것.
forms = []   # (a32, base?, base_w, index?, index_w, scale, has_disp_field)
# ── addr16: mod 0..2 x rm 0..7 (mod==3 은 MEM 아님)
m16 = {0:(1,1),1:(1,1),2:(1,1),3:(1,1),4:(1,0),5:(1,0),6:(1,0),7:(1,0)}  # rm -> (base?, index?)
for mod in (0,1,2):
    for rm in range(8):
        b,i = m16[rm]
        if mod==0 and rm==6: b,i = 0,0          # disp16 only
        forms.append((0,b,2,i,2,1, mod!=0 or (mod==0 and rm==6)))
# ── addr32: mod 0..2 x rm 0..7, rm==4 는 SIB 256 을 끈다
for mod in (0,1,2):
    for rm in range(8):
        if rm==4:
            for sib in range(256):
                sc = 1 << (sib>>6); idx = (sib>>3)&7; base = sib&7
                has_i = (idx != 4)
                has_b = not (base==5 and mod==0)
                forms.append((1,int(has_b),4,int(has_i),4,sc, mod!=0 or (base==5 and mod==0)))
        else:
            has_b = not (mod==0 and rm==5)
            forms.append((1,int(has_b),4,0,4,1, mod!=0 or (mod==0 and rm==5)))

def shape(f):
    a32,b,bw,i,iw,sc,hasdisp = f
    sh = {1:0,2:1,4:2,8:3}[sc]
    bc = 0 if not b else (2 if bw==2 else 1)
    ic = 0 if not i else (1 + (2 if iw==2 else 0) + (1 if sh else 0))
    return (bc, ic, a32)     # hd 는 disp «값» 이 정한다 — ModRM 의 함수가 아니다

S = set(shape(f) for f in forms)
print("EA 폼 조합 수      :", len(forms))
print("도달 (bc,ic,a32)   :", len(S), sorted(S))
print("hd 포함 도달 모양   :", len(S)*2, "(hd 는 값이므로 각 모양에 2)")
