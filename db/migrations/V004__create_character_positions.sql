-- V004: 캐릭터 위치 (zone_id 1 = 마을). 행이 없으면 저장 위치 없음 (첫 접속)
CREATE TABLE character_positions (
 character_id 	BIGINT UNSIGNED  NOT NULL,
 zone_id 	TINYINT UNSIGNED NOT NULL,
 x		FLOAT		 NOT NULL,
 y		FLOAT		 NOT NULL,
 z 		FLOAT		 NOT NULL,
 yaw		FLOAT		 NOT NULL,
 updated_at	DATETIME	 NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
 PRIMARY KEY (character_id, zone_id),
 CONSTRAINT fk_positions_character FOREIGN KEY (character_id)
	REFERENCES characters (character_id) ON DELETE CASCADE
) ENGINE = InnoDB;