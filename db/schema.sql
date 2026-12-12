-- =============================================================
-- WebFileServer 用户表
-- 只在 make mysql 模式下需要；文件后端（默认）不用这个脚本
--
-- 使用步骤：
--   mysql -uroot -p < db/schema.sql
--   # 然后在 webserver.ini 里把 mysql.enable 改成 true，填好账号密码
-- =============================================================

CREATE DATABASE IF NOT EXISTS `webserver`
    DEFAULT CHARACTER SET utf8mb4
    COLLATE utf8mb4_general_ci;

USE `webserver`;

CREATE TABLE IF NOT EXISTS `user` (
    `id`         INT UNSIGNED NOT NULL AUTO_INCREMENT COMMENT '主键',
    `username`   VARCHAR(32)  NOT NULL                COMMENT '用户名',
    `salt`       CHAR(32)     NOT NULL                COMMENT '口令盐（十六进制）',
    `passwd`     CHAR(64)     NOT NULL                COMMENT '口令散列 sha256(salt:password)',
    `created_at` TIMESTAMP    NOT NULL DEFAULT CURRENT_TIMESTAMP COMMENT '注册时间',
    PRIMARY KEY (`id`),
    UNIQUE KEY `uk_username` (`username`)
) ENGINE = InnoDB
  DEFAULT CHARSET = utf8mb4
  COMMENT = '注册用户表';
