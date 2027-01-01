from sklearn.metrics import roc_auc_score, f1_score
auc = roc_auc_score(y_true, y_prob)
f1 = f1_score(y_true, y_pred, average='macro')
print(f"AUC={auc:.4f}, F1={f1:.4f}")