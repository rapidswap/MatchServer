-- V006: 월드별 캐릭터. 이미 있는 캐릭터는 모두 월드 1(루페온)이 된다.
-- 이름은 월드와 상관없이 전체에서 하나다 (파티와 귓속말을 월드끼리 같이 쓴다).
-- 새 UNIQUE도 account_id로 시작하므로 fk_characters_account가 쓸 인덱스가 그대로 남는다.
ALTER TABLE characters
  ADD COLUMN world_id SMALLINT UNSIGNED NOT NULL DEFAULT 1 AFTER account_id,
  ADD UNIQUE KEY uk_account_world_slot (account_id, world_id, slot),
  DROP INDEX uk_account_slot;
