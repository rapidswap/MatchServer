-- V002: 계정당 캐릭터 4개 (가입할 때 서버가 클래스 4종을 랜덤 이름으로 생성)
CREATE TABLE characters (
  character_id BIGINT UNSIGNED  AUTO_INCREMENT PRIMARY KEY,
  account_id   BIGINT UNSIGNED  NOT NULL,
  slot         TINYINT UNSIGNED NOT NULL,              -- 0~3
  class_id     TINYINT UNSIGNED NOT NULL,              -- 1~4 (클래스 이름 매핑은 팀과 맞춤)
  name         VARCHAR(32)      NOT NULL UNIQUE,
  level        SMALLINT UNSIGNED NOT NULL DEFAULT 1,
  created_at   DATETIME         NOT NULL DEFAULT CURRENT_TIMESTAMP,
  UNIQUE KEY uk_account_slot (account_id, slot),
  CONSTRAINT fk_characters_account FOREIGN KEY (account_id)
    REFERENCES accounts (account_id) ON DELETE CASCADE
) ENGINE = InnoDB;