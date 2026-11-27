-- 已有数据库执行一次；旧文件首次查询下载元数据时补录 SHA-256。
USE tnv_storagedb;
ALTER TABLE t_file_01 ADD COLUMN sha256 char(64) DEFAULT NULL;
ALTER TABLE t_file_02 ADD COLUMN sha256 char(64) DEFAULT NULL;
ALTER TABLE t_file_03 ADD COLUMN sha256 char(64) DEFAULT NULL;
