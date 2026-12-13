(define (i8 data offset)
  (let ((value (ref data offset))) (if (< value 128) value (- value 256))))

(define (u16 data offset)
  (+ (ref data offset) (* 256 (ref data (+ offset 1)))))

(define (i16 data offset)
  (let ((value (u16 data offset)))
    (if (< value 32768) value (- value 65536))))

(define (u32 data offset)
  (+ (u16 data offset) (* 65536 (u16 data (+ offset 2)))))

(define (wad-name data offset length)
  (let loop ((index 0) (name ""))
    (if (or (= index length) (= 0 (ref data (+ offset index))))
        name
        (loop (+ index 1) (string-append name (string (char-upcase (integer->char (ref data (+ offset index))))))))))

(define wad
  (let* ((port (open-input-file (string-append (ref argv 0) "/data_shareware/doom1.wad")))
         (data (read-bytes/all port)))
    (close-input-port port)
    data))

(define lump-names
  (let ((size (bytevector-length wad)))
    (unless (and (>= size 12) (string=? (wad-name wad 0 4) "IWAD"))
      (error "Expected a DOOM IWAD"))
    (let ((count (u32 wad 4)) (directory (u32 wad 8)))
      (when (> (+ directory (* count 16)) size) (error "Truncated WAD directory"))
      (let ((names (make-vector count #f)))
        (let loop ((index 0) (entry directory))
          (when (< index count)
            (when (> (+ (u32 wad entry) (u32 wad (+ entry 4))) size)
              (error "Lump extends beyond WAD"))
            (setf! names index (wad-name wad (+ entry 8) 8))
            (loop (+ index 1) (+ entry 16))))
        names))))

(define (lump-number name)
  ;; Later entries override earlier entries with the same name.
  (let loop ((index (- (vector-length lump-names) 1)))
    (cond ((< index 0) (error (string-append "Missing lump: " name)))
          ((string=? name (ref lump-names index)) index)
          (else (loop (- index 1))))))

(define (lump-by-number index)
  (let* ((entry (+ (u32 wad 8) (* 16 index)))
         (start (u32 wad entry)))
    (bytevector-copy wad start (+ start (u32 wad (+ entry 4))))))

(define (lump name) (lump-by-number (lump-number name)))
