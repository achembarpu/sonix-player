// Package sonixtransfer serves the R1 transfer inbox behind the tailnet ACL.
package sonixtransfer

import (
	"errors"
	"html/template"
	"io"
	"io/fs"
	"mime"
	"net/http"
	"os"
	"slices"
	"strings"
	"sync"
	"unicode"
)

const limit = (1 << 32) - 1 // largest file on FAT32

var index = template.Must(template.New("inbox").Parse(`<!doctype html>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Sonix Wi-Fi Transfer</title>
<h1>Sonix Wi-Fi Transfer</h1>
<form action="/upload" method="post" enctype="multipart/form-data">
<label>Upload to Sonix Transfer <input type="file" name="file" required></label>
<button>Upload</button>
</form>
<ul>{{range .}}<li><a href="/download?name={{.}}">{{.}}</a></li>{{end}}</ul>`))

type Share struct {
	root   *os.Root
	host   string
	slots  chan struct{}
	mu     sync.Mutex
	active map[string]bool
	closed bool
	users  sync.WaitGroup
}

func Open(path, host string) (*Share, error) {
	root, err := os.OpenRoot(path)
	if err != nil {
		return nil, err
	}
	return &Share{root: root, host: host, slots: make(chan struct{}, 2), active: make(map[string]bool)}, nil
}

func (s *Share) Close() error {
	s.mu.Lock()
	s.closed = true
	s.mu.Unlock()
	s.users.Wait()
	return s.root.Close()
}

func filenameOK(name string) bool {
	return name != "" && len(name) <= 255 && !strings.HasPrefix(name, ".") &&
		!strings.HasSuffix(name, ".") && strings.TrimSpace(name) == name &&
		!strings.ContainsAny(name, `/\:<>"|?*`) && strings.IndexFunc(name, unicode.IsControl) < 0
}

func (s *Share) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	if !strings.EqualFold(r.Host, s.host) && !strings.EqualFold(r.Host, s.host+":443") {
		http.Error(w, "wrong host", http.StatusMisdirectedRequest)
		return
	}
	w.Header().Set("X-Content-Type-Options", "nosniff")
	w.Header().Set("Content-Security-Policy", "default-src 'none'; form-action 'self'; frame-ancestors 'none'")
	w.Header().Set("Cache-Control", "no-store")
	select {
	case s.slots <- struct{}{}:
		defer func() { <-s.slots }()
	default:
		http.Error(w, "transfer busy", http.StatusServiceUnavailable)
		return
	}
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		http.Error(w, "transfer session ended", http.StatusServiceUnavailable)
		return
	}
	s.users.Add(1)
	s.mu.Unlock()
	defer s.users.Done()
	switch {
	case r.Method == http.MethodGet && r.URL.Path == "/":
		s.list(w)
	case (r.Method == http.MethodGet || r.Method == http.MethodHead) && r.URL.Path == "/download":
		s.download(w, r)
	case r.Method == http.MethodPost && r.URL.Path == "/upload":
		if !strings.EqualFold(r.Header.Get("Origin"), "https://"+s.host) {
			http.Error(w, "upload must start from the transfer page", http.StatusForbidden)
			return
		}
		s.upload(w, r)
	default:
		http.NotFound(w, r)
	}
}

func (s *Share) list(w http.ResponseWriter) {
	dir, err := s.root.Open(".")
	if err != nil {
		http.Error(w, "card unavailable", http.StatusServiceUnavailable)
		return
	}
	defer dir.Close()
	entries, err := dir.ReadDir(2048)
	if err != nil && err != io.EOF {
		http.Error(w, "could not read inbox", http.StatusServiceUnavailable)
		return
	}
	var names []string
	s.mu.Lock()
	for _, entry := range entries {
		name := entry.Name()
		if filenameOK(name) && entry.Type().IsRegular() && !s.active[strings.ToLower(name)] {
			names = append(names, name)
		}
	}
	s.mu.Unlock()
	slices.Sort(names)
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	_ = index.Execute(w, names)
}

func (s *Share) download(w http.ResponseWriter, r *http.Request) {
	name := r.URL.Query().Get("name")
	if !filenameOK(name) {
		http.NotFound(w, r)
		return
	}
	s.mu.Lock()
	pending := s.active[strings.ToLower(name)]
	s.mu.Unlock()
	info, err := s.root.Lstat(name)
	if pending || err != nil || !info.Mode().IsRegular() {
		http.NotFound(w, r)
		return
	}
	file, err := s.root.Open(name)
	if err != nil {
		http.NotFound(w, r)
		return
	}
	defer file.Close()
	got, err := file.Stat()
	if err != nil || !os.SameFile(info, got) {
		http.NotFound(w, r)
		return
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	w.Header().Set("Content-Disposition", mime.FormatMediaType("attachment", map[string]string{"filename": name}))
	http.ServeContent(w, r, name, got.ModTime(), file)
}

func (s *Share) upload(w http.ResponseWriter, r *http.Request) {
	r.Body = http.MaxBytesReader(w, r.Body, limit+65536)
	reader, err := r.MultipartReader()
	if err != nil {
		http.Error(w, "expected a file upload", http.StatusBadRequest)
		return
	}
	part, err := reader.NextPart()
	if err != nil {
		http.Error(w, "missing file", http.StatusBadRequest)
		return
	}
	_, params, err := mime.ParseMediaType(part.Header.Get("Content-Disposition"))
	name := params["filename"]
	if err != nil || params["name"] != "file" || !filenameOK(name) {
		http.Error(w, "invalid filename", http.StatusBadRequest)
		return
	}
	key := strings.ToLower(name)
	s.mu.Lock()
	file, err := s.root.OpenFile(name, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0644)
	if err == nil {
		s.active[key] = true
	}
	s.mu.Unlock()
	if errors.Is(err, fs.ErrExist) {
		http.Error(w, "file already exists", http.StatusConflict)
		return
	}
	if err != nil {
		http.Error(w, "could not create file", http.StatusInsufficientStorage)
		return
	}
	ok := false
	defer func() {
		if !ok {
			_ = s.root.Remove(name)
		}
		s.mu.Lock()
		delete(s.active, key)
		s.mu.Unlock()
	}()
	n, copyErr := io.Copy(file, io.LimitReader(part, limit+1))
	if copyErr == nil && n <= limit {
		_, copyErr = reader.NextPart()
		if copyErr == io.EOF {
			copyErr = file.Sync()
		} else if copyErr == nil {
			copyErr = errors.New("expected one file")
		}
	}
	closeErr := file.Close()
	if n > limit || copyErr != nil || closeErr != nil || r.Context().Err() != nil {
		http.Error(w, "upload did not finish", http.StatusUnprocessableEntity)
		return
	}
	ok = true
	http.Redirect(w, r, "/", http.StatusSeeOther)
}
