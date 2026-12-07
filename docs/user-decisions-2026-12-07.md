# 사용자 결정이 필요한 언어 사항 (2026-12-07)

자동 개선 루프에서 발견했으나 **언어의 관찰 가능한 동작·문법·호환성을 바꾸므로**
메인테이너가 결정해야 하는 항목이다. 각 항목에 Rust/Go/Elixir 사례와 권장안을 적었다.
결정 전에는 구현하지 않는다. 같은 루프에서 직접 고친 결함은 아래 "수정 기록"에 있다.

## 결정 필요

| # | 항목 | 현재 동작 | 참고 언어 | 권장안 | 영향 |
|---|---|---|---|---|---|
| D1 | `bool` 출력 | `println(true)` → `1` (native/JS 동일) | Rust/Go `true`, Elixir `true` | `true`/`false` 출력 | 기존 출력·self-host `compiler.fg` 기대값 변경 |
| D2 | `println` 다중 인자 구분자 | `println(1, 2)` → `12` | Go `Println`은 공백, Rust는 포맷 문자열 | Go처럼 공백, 또는 `print`/`println` 분리 유지 후 포맷 문자열 도입 | 기존 출력 변경 |
| D3 | `bool`/`int` 암묵 변환 | `let b: bool = 5;` 통과 후 `5` 출력, `1 < 2 < 3` 통과 | Rust/Go 모두 거부 | 비교 결과만 `bool`, 정수→`bool` 대입과 비교 연쇄 거부 | self-host 코드가 int를 조건으로 쓰는 부분 검토 필요 |
| D4 | 같은 블록 재선언 | 이번에 **거부**로 수정(Go 방식). 이전에는 C 컴파일 오류 | Rust는 `let x = x + 1;` 섀도잉 허용 | Rust식 재바인딩을 원하면 C 백엔드에서 alpha-rename 필요(코루틴용 rename 기반 재사용 가능) | 문법 정책 |
| D5 | 문자열 `==`/`+` | 거부, `str_eq`/`str_concat` 필요 (진단에 안내 추가) | Rust/Go/Elixir 모두 값 비교 지원 | `==`/`!=`를 `fr_str_eq`로 낮추기, `+`는 JS와 같이 concat 허용 여부 결정 | 문법·소유권 정책(arena 수명) |
| D6 | 정수 오버플로 | native/JS 모두 2의 보수 wrap (0 나눗셈·`MIN/-1`만 trap) | Rust: debug panic/release wrap, Go: wrap | 기본 wrap 유지 + `--checked-arith` 또는 `checked_add` 계열 builtin | 성능 정책(`docs/integer-arithmetic.md`) |
| D7 | 부동소수 지수 리터럴 | `1e21` 파싱 오류 | 모든 참고 언어 지원 | lexer에 `e[+-]digits` 추가 | 문법 확장(비호환 없음) |
| D8 | 비트/시프트 연산자 | `<<`, `&`, `|`, `^` 없음 | Rust/Go 지원 | 연산자 추가, 시프트 폭 초과는 Go처럼 정의(결과 0) 또는 Rust처럼 trap | 문법 확장 |
| D9 | float 출력 성능 | 이번 수정은 `snprintf`/`strtod` 최단 왕복 탐색(최대 17회) | Rust/Go는 Ryū/Grisu 계열 | stdlib에 Ryū(Adams, PLDI 2018) 구현 `fr_print_f64` 추가 후 pin 갱신 | stdlib 릴리스·pin 필요 |
| D10 | 런타임 namespace | `fgu_` 접두사를 C 백엔드 예약으로 사용 | Go/Rust는 전부 mangling | 문서화로 충분한지, 모든 내부 심볼 mangling으로 갈지 | 생성 C 가독성/디버깅 |

## 수정 기록 (이번 루프에서 직접 고침)

| 커밋 | 결함 | 조치 |
|---|---|---|
| 5b79ab1 | `fn div`, `fn abs`, `let double`, `let linux`, `struct int64_t` 등이 생성 C에서 libc/키워드/매크로와 충돌해 C 컴파일 실패 | 예약 이름만 `fgu_` 접두사로 escape(단사 사상), extern·라이브러리·모듈 ABI 이름 보존 |
| 348b057 | native `println(1.5)` → `1`, `7 / 2.0` → `3` (JS는 정상) | 정수가 아닌 인자는 C 타입으로 출력기 선택, ECMA-262 Number::toString과 같은 최단 왕복 형식 |
| c5f5b76 | 같은 블록 재선언·매개변수 중복이 `--check` 통과 후 C 오류 | semantic 단계 진단 |
| 21b640a | 코루틴 안의 `for`/`match` 문이 **출력에서 통째로 사라짐**; 코루틴 중첩 블록 섀도잉이 바깥 값을 덮어씀; 조건식 괄호로 clang 경고 | 코루틴 `for`(C for, continue가 step 실행)·`match`(if-chain) 생성, 코루틴 지역변수 alpha-rename, 조건 괄호 정리 |
| 1442644 | 연산자 진단이 `'operator'`로만 표시 | 실제 연산자와 문자열 helper 안내 |

검증: Release 빌드 경고 없음, CTest 33/33, `forge-selfhost-verify` 통과, 신규 회귀 테스트
(`test_c_reserved_identifiers_are_escaped_for_native_output`,
`test_native_float_printing_matches_javascript_number_format`,
`test_coroutine_for_match_and_shadowing_survive_suspension`, 중복 바인딩 거부 사례).
