-- V003: 계정 닉네임 제거 (가입은 ID + 비밀번호만, 화면에 보이는 이름은 캐릭터 이름)
-- 컬럼을 지우면 그 컬럼의 UNIQUE 인덱스도 같이 지워진다.
ALTER TABLE accounts DROP COLUMN nickname;
