// Package sonixtransfer implements the Sonix Wi-Fi Transfer browser API for a
// tailnet session. All filesystem operations are rooted at the mounted card.
package sonixtransfer

import (
	"encoding/json"
	"errors"
	"io"
	"io/fs"
	"mime"
	"net/http"
	"os"
	"path"
	"strconv"
	"strings"
	"sync"
	"unicode"
)

const limit = (1 << 32) - 1 // largest file on FAT32
const browserRoot = "/data/mnt/sd_0"

type Share struct {
	root     *os.Root
	host     string
	page     []byte
	slots    chan struct{}
	mutation sync.Mutex
	mu       sync.Mutex
	pending  string
	closed   bool
	users    sync.WaitGroup
}

func Open(dir, host string, page []byte) (*Share, error) {
	root, err := os.OpenRoot(dir)
	if err != nil {
		return nil, err
	}
	return &Share{root: root, host: host, page: page, slots: make(chan struct{}, 2)}, nil
}

func (s *Share) Close() error {
	s.mu.Lock()
	s.closed = true
	s.mu.Unlock()
	s.users.Wait()
	return s.root.Close()
}

func filenameOK(name string) bool {
	return name != "" && len(name) <= 255 && !strings.HasSuffix(name, ".") &&
		strings.TrimSpace(name) == name && !strings.ContainsAny(name, `/\:<>"|?*`) &&
		strings.IndexFunc(name, unicode.IsControl) < 0
}

// Translate the card path used by the existing browser page. Keep the
// original components so traversal is rejected before resolving anything.
func cardPath(p string) (string, bool) {
	if p == browserRoot || p == browserRoot+"/" {
		return ".", true
	}
	rel, ok := strings.CutPrefix(p, browserRoot+"/")
	if !ok || len(rel) > 1024 {
		return "", false
	}
	rel = strings.TrimSuffix(rel, "/")
	for _, part := range strings.Split(rel, "/") {
		if !filenameOK(part) {
			return "", false
		}
	}
	return rel, true
}

// Expose regular files and directories only. os.Root still confines each
// operation if a component is changed while a request is in flight.
func (s *Share) cardInfo(rel string) (fs.FileInfo, error) {
	parts := strings.Split(rel, "/")
	var current string
	for i, part := range parts {
		current = path.Join(current, part)
		info, err := s.root.Lstat(current)
		if err != nil {
			return nil, err
		}
		if info.IsDir() || (i == len(parts)-1 && info.Mode().IsRegular()) {
			if i == len(parts)-1 {
				return info, nil
			}
			continue
		}
		return nil, fs.ErrPermission
	}
	return nil, fs.ErrNotExist
}

func (s *Share) isPending(rel string) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.pending != "" && strings.EqualFold(s.pending, rel)
}

func (s *Share) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	if !strings.EqualFold(r.Host, s.host) && !strings.EqualFold(r.Host, s.host+":443") {
		http.Error(w, "wrong host", http.StatusMisdirectedRequest)
		return
	}
	w.Header().Set("X-Content-Type-Options", "nosniff")
	w.Header().Set("Content-Security-Policy", "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; img-src data:; connect-src 'self'; frame-ancestors 'none'")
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

	switch r.Method {
	case http.MethodPost:
		if !strings.EqualFold(r.Header.Get("Origin"), "https://"+s.host) {
			http.Error(w, "changes must start from the transfer page", http.StatusForbidden)
			return
		}
		if !s.mutation.TryLock() {
			http.Error(w, "another file change is in progress", http.StatusConflict)
			return
		}
		defer s.mutation.Unlock()
		s.change(w, r)
	case http.MethodGet, http.MethodHead:
		switch r.URL.Path {
		case "/", "/index.html":
			w.Header().Set("Content-Type", "text/html; charset=utf-8")
			if r.Method == http.MethodGet {
				_, _ = w.Write(s.page)
			}
		case "/hostname":
			w.Header().Set("Content-Type", "text/plain; charset=utf-8")
			if r.Method == http.MethodGet {
				_, _ = io.WriteString(w, s.host)
			}
		case "/list", "/sonix-list":
			s.list(w, r)
		case "/download":
			s.download(w, r)
		default:
			http.NotFound(w, r)
		}
	default:
		http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
	}
}

func (s *Share) list(w http.ResponseWriter, r *http.Request) {
	rel, ok := cardPath(r.URL.Query().Get("path"))
	info, err := s.cardInfo(rel)
	if !ok || err != nil || !info.IsDir() {
		http.NotFound(w, r)
		return
	}
	dir, err := s.root.Open(rel)
	if err != nil {
		http.NotFound(w, r)
		return
	}
	defer dir.Close()
	prefix := browserRoot + "/"
	if rel != "." {
		prefix += rel + "/"
	}
	showHidden := r.URL.Query().Get("hidden") == "1"
	type entry struct {
		Path string `json:"path"`
		Name string `json:"name"`
		Time string `json:"ctime"`
		Size *int64 `json:"size,omitempty"`
	}
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	_, _ = io.WriteString(w, "[")
	enc := json.NewEncoder(w)
	written := false
	for {
		files, err := dir.Readdir(128)
		for _, file := range files {
			name := file.Name()
			if !filenameOK(name) || (!showHidden && strings.HasPrefix(name, ".")) ||
				(!file.IsDir() && !file.Mode().IsRegular()) || s.isPending(path.Join(rel, name)) {
				continue
			}
			row := entry{Path: prefix + name, Name: name, Time: strconv.FormatInt(file.ModTime().Unix(), 10)}
			if file.IsDir() {
				row.Path += "/"
			} else {
				size := file.Size()
				row.Size = &size
			}
			if written {
				_, _ = io.WriteString(w, ",")
			}
			if enc.Encode(row) != nil {
				return
			}
			written = true
		}
		if err != nil || len(files) == 0 {
			break
		}
	}
	_, _ = io.WriteString(w, "]")
}

func (s *Share) download(w http.ResponseWriter, r *http.Request) {
	rel, ok := cardPath(r.URL.Query().Get("path"))
	if !ok || s.isPending(rel) {
		http.NotFound(w, r)
		return
	}
	info, err := s.cardInfo(rel)
	if err != nil || !info.Mode().IsRegular() {
		http.NotFound(w, r)
		return
	}
	file, err := s.root.Open(rel)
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
	w.Header().Set("Content-Disposition", mime.FormatMediaType("attachment", map[string]string{"filename": info.Name()}))
	http.ServeContent(w, r, info.Name(), got.ModTime(), file)
}

func (s *Share) change(w http.ResponseWriter, r *http.Request) {
	if r.URL.Path == "/upload" {
		s.upload(w, r)
		return
	}
	r.Body = http.MaxBytesReader(w, r.Body, 8192)
	if err := r.ParseForm(); err != nil {
		http.Error(w, "invalid form", http.StatusBadRequest)
		return
	}
	key := "path"
	if r.URL.Path == "/move" {
		key = "oldPath"
	}
	rel, ok := cardPath(r.PostForm.Get(key))
	if !ok || rel == "." {
		http.Error(w, "invalid card path", http.StatusBadRequest)
		return
	}
	var err error
	switch r.URL.Path {
	case "/create":
		if parent, e := s.cardInfo(path.Dir(rel)); e != nil || !parent.IsDir() {
			err = fs.ErrNotExist
		} else {
			err = s.root.Mkdir(rel, 0755)
		}
	case "/delete":
		if _, err = s.cardInfo(rel); err == nil {
			err = s.root.RemoveAll(rel)
		}
	case "/move":
		to, ok := cardPath(r.PostForm.Get("newPath"))
		if !ok || to == "." {
			http.Error(w, "invalid destination", http.StatusBadRequest)
			return
		}
		err = s.move(rel, to)
	default:
		http.NotFound(w, r)
		return
	}
	if err == nil {
		w.WriteHeader(http.StatusNoContent)
	} else if errors.Is(err, fs.ErrExist) {
		http.Error(w, "name already exists", http.StatusConflict)
	} else {
		http.Error(w, "file change failed", http.StatusBadRequest)
	}
}

func (s *Share) move(from, to string) error {
	source, err := s.cardInfo(from)
	if err != nil {
		return err
	}
	if parent, err := s.cardInfo(path.Dir(to)); err != nil || !parent.IsDir() {
		return fs.ErrNotExist
	}
	if target, err := s.root.Lstat(to); err == nil {
		if !strings.EqualFold(from, to) || !os.SameFile(source, target) {
			return fs.ErrExist
		}
	} else if !errors.Is(err, fs.ErrNotExist) {
		return err
	}
	return s.root.Rename(from, to)
}

func (s *Share) upload(w http.ResponseWriter, r *http.Request) {
	r.Body = http.MaxBytesReader(w, r.Body, limit+65536)
	reader, err := r.MultipartReader()
	if err != nil {
		http.Error(w, "expected a file upload", http.StatusBadRequest)
		return
	}
	directory, err := reader.NextPart()
	if err != nil || directory.FormName() != "path" || directory.FileName() != "" {
		http.Error(w, "missing upload directory", http.StatusBadRequest)
		return
	}
	dir, err := io.ReadAll(io.LimitReader(directory, 1050))
	rel, ok := cardPath(string(dir))
	info, dirErr := s.cardInfo(rel)
	if err != nil || !ok || dirErr != nil || !info.IsDir() {
		http.Error(w, "invalid upload directory", http.StatusBadRequest)
		return
	}
	part, err := reader.NextPart()
	if err != nil {
		http.Error(w, "missing file", http.StatusBadRequest)
		return
	}
	_, params, err := mime.ParseMediaType(part.Header.Get("Content-Disposition"))
	name := params["filename"]
	if err != nil || params["name"] != "files[]" || !filenameOK(name) {
		http.Error(w, "invalid filename", http.StatusBadRequest)
		return
	}
	filePath := path.Join(rel, name)
	s.mu.Lock()
	file, err := s.root.OpenFile(filePath, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0644)
	if err == nil {
		s.pending = filePath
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
	complete := false
	defer func() {
		if !complete {
			_ = s.root.Remove(filePath)
		}
		s.mu.Lock()
		s.pending = ""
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
	complete = true
	w.WriteHeader(http.StatusNoContent)
}
