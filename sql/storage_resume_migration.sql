-- 在全部 Storage 升级之前执行一次；不删除已有文件元数据。
USE tnv_storagedb;
CREATE TABLE IF NOT EXISTS `t_upload_session` (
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
