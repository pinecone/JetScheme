;; Japan 0xa95..0xaf4: calibration endpoints come from the cabinet, not
;; the range of samples seen during a race.
(define (calibrate-control raw low high)
  (unless (< low high) (error "Invalid OutRunners control calibration"))
  (quotient (* 255 (- (max low (min raw high)) low)) (- high low)))

;; Japan 0xb16 and 0xc27: start is bit 6. The radio buttons occupy
;; bits 8..10; the shifter occupies bits 4 and 5.
(define (driver-buttons up? down? start? music? previous? next?)
  (+ (if up? 16 0) (if down? 32 0) (if start? 64 0)
     (if music? 256 0) (if previous? 512 0) (if next? 1024 0)))

;; dos:dequeue-key-event interns digit names as symbols, not numbers.
(define radio-previous-key (string->symbol "1"))
(define radio-next-key (string->symbol "2"))

(define (radio-key-press key)
  (driver-buttons #f #f (or (eq? key 'enter) (eq? key 'return)) (eq? key 'm)
                  (eq? key radio-previous-key) (eq? key radio-next-key)))

(define DriverInput
  (struct 'DriverInput '(wheel accelerator brake buttons previous pressed released
                        samples write-index read-index)))

(define (make-driver-input)
  (DriverInput 0 0 0 0 0 0 0 (make-vector 8 0) 0 0))

;; Japan 0xb6b..0xb9f and 0xc35..0xc59: the wheel reverses after
;; calibration. Only the digital controls pass through the sample ring.
(define (sample-controls! input wheel accelerator brake buttons)
  (let ((index (ref input 'write-index)))
    (setf! input 'wheel (- 255 wheel))
    (setf! input 'accelerator accelerator)
    (setf! input 'brake brake)
    (setf! (ref input 'samples) index buttons)
    (setf! input 'write-index (bitwise-and (+ index 1) 7))))

;; Japan 0xc5a..0xc8f: the two cursors advance independently. This is
;; not a FIFO with an empty check; a read always advances one slot.
(define (latch-controls! input)
  (let* ((index (ref input 'read-index))
         (current (ref (ref input 'samples) index))
         (previous (ref input 'buttons))
         (changed (bitwise-xor current previous)))
    (setf! input 'read-index (bitwise-and (+ index 1) 7))
    (setf! input 'previous previous)
    (setf! input 'buttons current)
    (setf! input 'pressed (bitwise-and changed current))
    (setf! input 'released (bitwise-and changed previous))))
