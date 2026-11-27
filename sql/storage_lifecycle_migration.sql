-- 已存在的 tnv_storagedb 只需执行一次；不删除数据。
USE tnv_storagedb;

ALTER TABLE t_file_01
  ADD INDEX idx_file_status_updated (status, update_time);
ALTER TABLE t_file_02
  ADD INDEX idx_file_status_updated (status, update_time);
ALTER TABLE t_file_03
  ADD INDEX idx_file_status_updated (status, update_time);
