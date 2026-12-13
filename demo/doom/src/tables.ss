(define (fixed value) (/ (floor (* value 65536)) 65536))
(define (fixed-div numerator denominator)
  (if (>= (abs numerator) (* 16384 (abs denominator)))
      (if (eq? (< numerator 0) (< denominator 0)) (/ 2147483647 65536) -32768)
      (/ (truncate (/ (* 65536 numerator) denominator)) 65536)))

(define (approx-distance dx dy)
  (- (+ (abs dx) (abs dy)) (fixed (/ (min (abs dx) (abs dy)) 2))))

(define (read-table name count decode)
  (let* ((port (open-input-file (string-append (ref argv 0) "/src/" name ".bin")))
         (bytes (read-bytes/all port)) (values (make-vector count 0)))
    (close-input-port port)
    (unless (= (bytevector-length bytes) (* count 4)) (error (string-append "Invalid table: " name)))
    (let load ((index 0))
      (when (< index count)
        (setf! values index (decode bytes (* 4 index)))
        (load (+ index 1))))
    values))

;; tables.c includes a separate final quarter for finecosine. Twelve values
;; there differ from wrapping the lookup to the start of finesine.
(define fine-angles
  (read-table "finesine" 10240
    (lambda (bytes offset) (+ (i16 bytes (+ offset 2)) (/ (u16 bytes offset) 65536)))))
(define fine-tangents
  (read-table "finetangent" 4096
    (lambda (bytes offset) (+ (i16 bytes (+ offset 2)) (/ (u16 bytes offset) 65536)))))
(define slope-angles (read-table "tantoangle" 2049 u32))
(define (fine-sine index) (ref fine-angles index))
(define (fine-cosine index) (ref fine-angles (+ 2048 index)))

(define (binary-angle dx dy)
  (let* ((horizontal (abs dx)) (vertical (abs dy)) (wide (> horizontal vertical))
         (denominator (floor (* 256 (max horizontal vertical))))
         (numerator (modulo (floor (* 524288 (min horizontal vertical))) 4294967296))
         (slope (if (< denominator 2) 2048 (min 2048 (quotient numerator denominator))))
         (angle (ref slope-angles slope)))
    (cond ((and (= dx 0) (= dy 0)) 0)
          ((>= dx 0)
           (if (>= dy 0)
               (if wide angle (- #x3fffffff angle))
               (if wide (modulo (- angle) #x100000000) (+ #xc0000000 angle))))
          ((>= dy 0) (if wide (- #x7fffffff angle) (+ #x40000000 angle)))
          (else (if wide (+ #x80000000 angle) (- #xbfffffff angle))))))

(define radians-per-degree (/ 3.141592653589793 180))
(define (point-angle dx dy) (* (binary-angle dx dy) (/ 360 #x100000000)))
