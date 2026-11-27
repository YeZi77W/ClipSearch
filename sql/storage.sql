DROP DATABASE IF EXISTS tnv_storagedb;
CREATE DATABASE tnv_storagedb;
USE tnv_storagedb;

CREATE TABLE `t_upload_session` (
  `fileid` varchar(128) NOT NULL,
  `appid` varchar(16) NOT NULL,
  `userid` varchar(128) NOT NULL,
  `file_path` varchar(512) NOT NULL,
  `file_size` bigint(20) NOT NULL,
  `committed_offset` bigint(20) NOT NULL DEFAULT 0,
  `sha256` char(64) NOT NULL,
  `status` tinyint NOT NULL DEFAULT 0,
  `update_time` timestamp NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (`fileid`),
  KEY `idx_upload_status_updated` (`status`, `update_time`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE `t_file_01` (
  `id` varchar(256) NOT NULL DEFAULT '' COMMENT '文件ID',
  `appid` varchar(32) DEFAULT NULL,
  `userid` varchar(128) DEFAULT NULL,
  `status` tinyint(4) DEFAULT NULL,
  `file_path` varchar(512) DEFAULT NULL,
  `file_size` bigint(20) DEFAULT NULL,
  `sha256` char(64) DEFAULT NULL,
  `create_time` timestamp NULL DEFAULT CURRENT_TIMESTAMP,
  `update_time` timestamp NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (`id`),
  KEY `idx_file_status_updated` (`status`, `update_time`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE `t_file_02` (
  `id` varchar(256) NOT NULL DEFAULT '' COMMENT '文件ID',
  `appid` varchar(32) DEFAULT NULL,
  `userid` varchar(128) DEFAULT NULL,
  `status` tinyint(4) DEFAULT NULL,
  `file_path` varchar(512) DEFAULT NULL,
  `file_size` bigint(20) DEFAULT NULL,
  `sha256` char(64) DEFAULT NULL,
  `create_time` timestamp NULL DEFAULT CURRENT_TIMESTAMP,
  `update_time` timestamp NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (`id`),
  KEY `idx_file_status_updated` (`status`, `update_time`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE `t_file_03` (
  `id` varchar(256) NOT NULL DEFAULT '' COMMENT '文件ID',
  `appid` varchar(32) DEFAULT NULL,
  `userid` varchar(128) DEFAULT NULL,
  `status` tinyint(4) DEFAULT NULL,
  `file_path` varchar(512) DEFAULT NULL,
  `file_size` bigint(20) DEFAULT NULL,
  `sha256` char(64) DEFAULT NULL,
  `create_time` timestamp NULL DEFAULT CURRENT_TIMESTAMP,
  `update_time` timestamp NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (`id`),
  KEY `idx_file_status_updated` (`status`, `update_time`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
