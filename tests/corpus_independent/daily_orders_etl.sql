INSERT INTO dw.fact_daily_sales (sale_date, store_id, total_amount)
SELECT DATE(created_at), store_id, SUM(amount)
FROM raw.orders WHERE status = 'PAID' GROUP BY 1, 2;