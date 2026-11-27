CREATE DATABASE IF NOT EXISTS clipsearch CHARACTER SET utf8mb4;
USE clipsearch;

CREATE TABLE IF NOT EXISTS videos (
    id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
    name VARCHAR(255) NOT NULL,
    duration_ms BIGINT UNSIGNED NOT NULL,
    size_bytes BIGINT UNSIGNED NOT NULL,
    created_at DATETIME(6) NOT NULL,
    deleted_at DATETIME(6) NULL DEFAULT NULL,
    storage_deleted_at DATETIME(6) NULL DEFAULT NULL,
    INDEX videos_visible_created (deleted_at, created_at, id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
