# Chat template formats
ChatML wraps each turn as <|im_start|>role ... <|im_end|>.
Llama 3 uses <|start_header_id|>role<|end_header_id|> and ends a turn with <|eot_id|>.
Using the wrong template lowers answer quality, so read it from the model metadata.
