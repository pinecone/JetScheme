(define GameAssignments
  (struct 'GameAssignments '(difficulty time-adjustments wheel-reaction advertise-sound)))

;; Japan 0xd647 and 0xdc42: the network settings include the difficulty
;; byte and six signed time adjustments, but not the two cabinet switches.
;; The stage order is pre-stage, stages 1 through 4, then final stage.
(define (read-race-settings! settings bytes start)
  (unless (and (>= start 0) (<= (+ start 7) (bytevector-length bytes)))
    (error "Truncated OutRunners race settings"))
  (let ((difficulty (ref bytes start))
        (times (make-vector 6 0)))
    (when (> difficulty 7) (error "Invalid OutRunners difficulty"))
    (let loop ((stage 0))
      (when (< stage 6)
        (let* ((raw (ref bytes (+ start 1 stage)))
               (seconds (if (< raw 128) raw (- raw 256))))
          (unless (and (>= seconds -5) (<= seconds 5))
            (error "Invalid OutRunners time adjustment"))
          (setf! times stage seconds))
        (loop (+ stage 1))))
    (setf! settings 'difficulty difficulty)
    (setf! settings 'time-adjustments times)))

(define (write-race-settings! settings bytes start)
  (unless (and (>= start 0) (<= (+ start 7) (bytevector-length bytes)))
    (error "Truncated OutRunners race settings"))
  (setf! bytes start (ref settings 'difficulty))
  (let ((times (ref settings 'time-adjustments)))
    (let loop ((stage 0))
      (when (< stage 6)
        (setf! bytes (+ start 1 stage) (bitwise-and (ref times stage) 255))
        (loop (+ stage 1))))))

;; Japan 0x1deac dispatches by cursor position. The six time rows all
;; execute 0x1de44; selecting a row advances its value, not the cursor.
(define (select-assignment! settings row)
  (cond
    ((= row 0)
     (setf! settings 'difficulty (bitwise-and (+ 1 (ref settings 'difficulty)) 7)))
    ((and (>= row 1) (<= row 6))
     (let* ((times (ref settings 'time-adjustments))
            (stage (- row 1))
            (next (+ 1 (ref times stage))))
       (setf! times stage (if (> next 5) -5 next))))
    ((= row 7) (setf! settings 'wheel-reaction (not (ref settings 'wheel-reaction))))
    ((= row 8) (setf! settings 'advertise-sound (not (ref settings 'advertise-sound))))
    ((= row 9) #f)
    (else (error "Invalid OutRunners assignment row")))
  (if (= row 9) 'exit 'redraw))

;; Japan 0x1dd9a: zero has its own label rather than a signed seconds value.
(define (time-adjustment-label seconds)
  (cond ((zero? seconds) "NORMAL")
        ((positive? seconds) (string-append "+" (number->string seconds) "SEC"))
        (else (string-append (number->string seconds) "SEC"))))
