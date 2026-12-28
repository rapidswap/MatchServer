-- V005: 레이드 클리어 기록. 파티 한 번의 클리어가 raid_clears 한 행이고, clear_id가 가장 작은 행이 전 서버 최초 클리어.
-- 주간 입장 제한도 이 기록으로 판단한다 (마지막 클리어가 이번 주 수요일 06시 이후인가). 초기화 때 지우지 않는다.
CREATE TABLE raid_clears (
  clear_id   BIGINT UNSIGNED  AUTO_INCREMENT PRIMARY KEY,
  raid_id    TINYINT UNSIGNED NOT NULL,                -- 1 = 카멘
  cleared_at TIMESTAMP        NOT NULL,                -- 서버가 결과를 받은 시각 (UTC로 저장된다)
  KEY ix_raid_clears_raid (raid_id, clear_id)
) ENGINE = InnoDB;

-- 이름과 클래스는 클리어 당시 값. 캐릭터가 지워져도 최초 클리어 기록이 남도록 characters에 FK를 걸지 않는다.
CREATE TABLE raid_clear_members (
  clear_id     BIGINT UNSIGNED  NOT NULL,
  character_id BIGINT UNSIGNED  NOT NULL,
  slot         TINYINT UNSIGNED NOT NULL,              -- 방에 들어온 순서 (화면 표시 순서)
  class_id     TINYINT UNSIGNED NOT NULL,
  name         VARCHAR(32)      NOT NULL,
  PRIMARY KEY (clear_id, character_id),
  KEY ix_raid_clear_members_character (character_id),
  CONSTRAINT fk_raid_clear_members_clear FOREIGN KEY (clear_id)
    REFERENCES raid_clears (clear_id) ON DELETE CASCADE
) ENGINE = InnoDB;
