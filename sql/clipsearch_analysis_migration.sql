USE clipsearch;

ALTER TABLE videos
    ADD COLUMN analysis_status ENUM('analyzing', 'completed', 'failed') NULL DEFAULT NULL;
