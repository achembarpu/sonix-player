package localapi

import (
	"encoding/json"
	"net/http"
)

func init() { Register("sonix-transfer", (*Handler).serveSonixTransfer) }

func (h *Handler) serveSonixTransfer(w http.ResponseWriter, r *http.Request) {
	if !h.PermitWrite {
		http.Error(w, "access denied", http.StatusForbidden)
		return
	}
	if r.Method != http.MethodPost {
		http.Error(w, "POST required", http.StatusMethodNotAllowed)
		return
	}
	var req struct{ On bool }
	if err := json.NewDecoder(http.MaxBytesReader(w, r.Body, 128)).Decode(&req); err != nil {
		http.Error(w, "invalid transfer request", http.StatusBadRequest)
		return
	}
	url, err := h.b.SetSonixTransfer(req.On)
	if err != nil {
		http.Error(w, err.Error(), http.StatusConflict)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(struct{ URL string }{url})
}
