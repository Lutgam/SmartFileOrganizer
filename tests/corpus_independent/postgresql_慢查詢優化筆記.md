## EXPLAIN ANALYZE 檢查重點
1. 觀察是否出現 Seq Scan 全表掃描
2. 確認複合索引欄位順序是否符合 WHERE 與 ORDER BY
3. 避免在索引欄位套用函式。