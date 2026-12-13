(define (level-name number) (string-append "E1M" (number->string number)))

(define (setup-level! level)
  (clear-sounds!)
  (set! current-map-marker (ref level 0))
  (connect-sectors! level)
  (spawn-things! level)
  (spawn-lights! level)
  level)

(define (load-level marker)
  (set! misc-index 0)
  (set! fuzz-position 0)
  (setup-level! (load-map-data marker)))

(define (restart-level! level)
  (let ((fresh (load-map-data (ref level 0))))
    (setf! fresh 12 (random-index level))
    (let copy ((index 0))
      (when (< index (vector-length level))
        (setf! level index (ref fresh index))
        (copy (+ index 1))))
    (spawn-player! (setup-level! level))))

(define (next-map page exit)
  (cond ((= page 8) #f) ((eq? exit 'secret) 9) ((= page 9) 4) (else (+ page 1))))

(define (continue-game! previous number)
  (let ((level (load-map-data (level-name number))))
    (setf! level 12 (random-index previous))
    (setup-level! level)
    (if (= health 0) (spawn-player! level) (enter-level! level))
    level))

(define attract-pages '#("TITLEPIC" "DEMO1" "CREDIT" "DEMO2" "HELP2" "DEMO3"))

(define (open-demo name)
  (let* ((data (lump name)) (length (bytevector-length data)))
    (unless (and (>= length 14) (= (ref data 0) 109) (= (ref data 1) 2) (= (ref data 2) 1)
                 (= (u32 data 4) 0) (= (ref data 8) 0) (= (u32 data 9) 1)
                 (= (modulo (- length 14) 4) 0) (= (ref data (- length 1)) 128))
      (error "Unexpected shareware demo format"))
    data))

(define (demo-length data) (quotient (- (bytevector-length data) 14) 4))

;; The command cursor belongs to playback, not the map clock. Rebirth resets
;; leveltime but must not rewind the input stream or the gameplay RNG.
(define (demo-command! data tic)
  (let ((offset (+ 13 (* 4 tic))))
    (when (= (ref data offset) 128) (error "Early demo end"))
    (let ((buttons (ref data (+ offset 3))))
      (unless (< buttons 4) (error "Unexpected command in shareware demo"))
      (player-tick! (i8 data offset) (i8 data (+ offset 1)) (* 256 (i8 data (+ offset 2)))
                    (not (= 0 (bitwise-and buttons 2))) (not (= 0 (bitwise-and buttons 1))) #f))))
