(include "sound-stream.ss")

;; The first eight 10-byte channel records of a setup belong to this output.
;; Controller 32 installs them together with the sample page (Z80 0x098c).
(define MusicChannel (struct 'MusicChannel '(program transpose volume bend-table bend vibrato depth)))
(define MusicSequencer
  (struct 'MusicSequencer '(active? playlist-ptr stream page channels voices voice-notes pitches velocities lfo-phases next
                           level fade-period fade-count fade-steps)))

(define (make-note-sequencer samples count)
  (let ((voices (make-vector count #f)))
    (let loop ((index 0))
      (when (< index count)
        (setf! voices index (make-multipcm-voice (ref samples 0) 0 65536 0 0 #f #f))
        (loop (+ index 1))))
    (MusicSequencer #f 0 (make-sound-stream) 2 (make-vector 16 #f) voices (make-vector count -1)
                    (make-vector count 0) (make-vector count 0) (make-vector count 0) 0 127 #f 0 0)))

(define (make-music-sequencer samples) (make-note-sequencer samples 10))

(define (set-music-setup! seq sp setup)
  (let ((base (rom-u16 sp (+ 6215 (* 2 setup)))))
    (load-note-channels! seq sp base 80)))

;; Z80 0x0316 copies 80 music bytes, skips the page, then copies 50
;; effect bytes. Station changes at 0x098c replace only the music records.
(define (load-note-channels! seq sp base size)
  (setf! seq 'page (ref sp (+ base size)))
  (let loop ((pos base))
    (when (< pos (+ base size))
      (let ((channel (ref sp (+ pos 1))))
        (setf! (ref seq 'channels) channel
               (MusicChannel (ref sp (+ pos 3)) (rom-i8 sp (+ pos 4)) (quotient (ref sp (+ pos 2)) 2)
                             (rom-u16 sp (+ 9542 (* 2 (ref sp (+ pos 9))))) 0
                             (quotient (ref sp (+ pos 6)) 8) 0)))
      (loop (+ pos 10)))))

;; Return sample number and pitch register word. Drum entries contain their own
;; OCT/FNS high byte; melodic zones supply fine and octave offsets (0x057d).
(define (multipcm-instrument-sample sp program note)
  (if (>= program 240)
      (let* ((base (rom-u16 sp (+ 11685 (* 2 (- program 240)))))
             (entry (+ base (* 3 note))) (sid (ref sp (+ entry 2))))
        (and (< sid 255) (cons sid (* 256 (ref sp entry)))))
      (let ((ptr (rom-u16 sp (+ 7106 (* 2 program)))))
        (and (= 1 (ref sp ptr))
             (let scan ((pos (+ ptr 1)))
               (if (< (ref sp pos) (min note 127)) (scan (+ pos 4))
                   (let* ((key (ref sp (+ 8034 note)))
                          (table (rom-u16 sp (+ 8366 (* 2 (modulo key 16)))))
                          (pitch (+ (rom-u16 sp (+ table (* 2 (ref sp (+ pos 2)))))
                                    (* 256 (+ (bitwise-and key 240) (ref sp (+ pos 3)))))))
                     (cons (ref sp (+ pos 1)) (modulo pitch 65536)))))))))

(define (stop-music! seq)
  (setf! seq 'active? #f)
  (setf! seq 'next 0)
  (setf! seq 'level 127)
  (setf! seq 'fade-period #f)
  (setf! seq 'fade-count 0)
  (setf! seq 'fade-steps 0)
  (setf! (ref seq 'stream) 'pos #f)
  (let loop ((index 0))
    (when (< index (vector-length (ref seq 'voices)))
      (setf! (ref (ref seq 'voices) index) 'active? #f)
      (setf! (ref seq 'voice-notes) index -1)
      (loop (+ index 1)))))

(define (load-music-pattern! seq sp)
  (let* ((ptr (ref seq 'playlist-ptr)) (code (ref sp ptr))
         (pos (if (= code 240) (rom-u16 sp (+ ptr 1)) ptr)) (pattern (ref sp pos)))
    (if (or (zero? pattern) (>= pattern 240)) (stop-music! seq)
        (let* ((entry (rom-u16 sp (+ 17307 (* 2 pattern))))
               (bank (ref sp (+ entry 1))) (addr (rom-u16 sp (+ entry 2))))
          (setf! seq 'playlist-ptr (+ pos 1))
          (start-sound-stream! (ref seq 'stream) (if (< addr 40960) addr (+ (* bank 8192) (- addr 40960))))))))

(define (start-music-track! seq sp cmd)
  (stop-music! seq)
  (let ((ptr (rom-u16 sp (+ 17627 (* 2 cmd)))))
    (when (= (ref sp ptr) 16)
      (set-music-setup! seq sp 0)
      (setf! seq 'active? #t)
      (setf! seq 'playlist-ptr (+ ptr 1))
      (load-music-pattern! seq sp))))

(define (release-note! seq key)
  (let ((voices (ref seq 'voices)) (notes (ref seq 'voice-notes)))
    (let loop ((index 0))
      (when (< index (vector-length voices))
        (when (= key (ref notes index))
          (let ((voice (ref voices index)))
            (if (= 15 (ref (ref voice 'sample) 'release))
                (setf! voice 'active? #f)
                (setf! voice 'env-stage 'release)))
          (setf! notes index -1))
        (loop (+ index 1))))))

;; Preserve the mixer's normal track balance; scale the note by the
;; fraction of controller 16 remaining during a fade.
(define (note-gain seq settings velocity)
  (let ((gain (quotient (* velocity (ref settings 'volume)) 256)) (level (ref seq 'level)))
    (if (zero? (ref seq 'fade-steps)) gain
        (quotient (* gain (- level (ref seq 'fade-steps))) level))))

(define (play-note! seq sp samples channel note velocity)
  (let* ((settings (ref (ref seq 'channels) channel)) (program (ref settings 'program))
         (pitch-note (+ note (ref settings 'transpose)))
         (info (multipcm-instrument-sample sp program pitch-note))
         (voices (ref seq 'voices)) (count (vector-length voices)))
    (when info
      (let find ((offset 0))
        (let* ((index (modulo (+ offset (ref seq 'next)) count)) (voice (ref voices index)))
          (if (and (< offset count) (ref voice 'active?)) (find (+ offset 1))
              (let ((sample (ref samples (car info)))
                    (gain (note-gain seq settings velocity)))
                (setf! (ref seq 'velocities) index velocity)
                (setf! (ref seq 'lfo-phases) index 0)
                (start-pcm-voice! voice sample (ref seq 'page) (cdr info) gain
                                  (and (< program 240) (> (- (ref sample 'length) (ref sample 'loop)) 1))
                                  'attack)
                (setf! (ref seq 'pitches) index (ref voice 'step))
                (setf! (ref seq 'voice-notes) index (+ (* 128 channel) note))
                (setf! seq 'next (modulo (+ index 1) count)))))))))

;; 0x065c: reduce a 14-bit bend to a signed table index. Each channel's
;; range table gives the magnitude in sixteenths of a semitone.
(define (bend-channel! settings sp low high)
  (let* ((offset (- (+ (* 4 high) (quotient low 32)) 256))
         (steps (ref sp (+ (ref settings 'bend-table) (min 255 (abs offset))))))
    (setf! settings 'bend (if (negative? offset) (- steps) steps))))

(define vibrato-hz (vector 0.168 2.019 3.196 4.206 5.215 5.888 6.224 7.066))
(define vibrato-cents (vector 0 3.378 5.065 6.750 10.114 20.170 40.180 79.307))

(define (modulate-note! seq index voice)
  (let ((key (ref (ref seq 'voice-notes) index)))
    (when (>= key 0)
      (let* ((settings (ref (ref seq 'channels) (quotient key 128)))
             (phase (ref (ref seq 'lfo-phases) index))
             (next (+ phase (* (ref vibrato-hz (ref settings 'vibrato)) sound-tick-seconds)))
             (wave (- 1 (* 4 (abs (- phase 0.5)))))
             (cents (+ (* 6.25 (ref settings 'bend)) (* wave (ref vibrato-cents (ref settings 'depth)))))
             (pitch (ref (ref seq 'pitches) index))
             (gain (note-gain seq settings (ref (ref seq 'velocities) index))))
        (setf! (ref seq 'lfo-phases) index (- next (floor next)))
        (setf! voice 'step (if (zero? cents) pitch (round (* pitch (expt 2 (/ cents 1200))))))
        (setf! voice 'gain-left gain)
        (setf! voice 'gain-right gain)))))

(define (dispatch-note! seq sp samples kind channel first value)
  (cond ((= kind 8) (release-note! seq (+ (* 128 channel) value)))
        ((= kind 9)
         (if (zero? value) (release-note! seq (+ (* 128 channel) first))
             (play-note! seq sp samples channel first value)))
        ((= kind 11)
         (cond ((= first 32) (set-music-setup! seq sp value))
               ((= first 16) (unless (ref seq 'fade-period) (setf! seq 'level value)))
               ((= first 7) (setf! (ref (ref seq 'channels) channel) 'volume value))
               ((= first 1) (setf! (ref (ref seq 'channels) channel) 'depth (quotient value 16)))))
        ((= kind 12) (setf! (ref (ref seq 'channels) channel) 'program value))
        ((= kind 14) (bend-channel! (ref (ref seq 'channels) channel) sp first value))))

(define (step-notes! seq)
  (let loop ((index 0))
    (when (< index (vector-length (ref seq 'voices)))
      (let ((voice (ref (ref seq 'voices) index)))
        (when (and (ref voice 'active?) (not (eq? (ref voice 'env-stage) 'hold)))
          (modulate-note! seq index voice)
          (step-voice-envelope! voice)))
      (loop (+ index 1)))))

;; Z80 0x42e2 runs before the stream. The first decrement is immediate;
;; the reload value counts intervening ticks, not the decrement itself.
(define (step-music-tick! seq sp samples)
  (when (and (ref seq 'active?) (ref seq 'fade-period))
    (cond ((positive? (ref seq 'fade-count))
           (setf! seq 'fade-count (- (ref seq 'fade-count) 1)))
          ((>= (+ 1 (ref seq 'fade-steps)) (ref seq 'level)) (stop-music! seq))
          (else
           (setf! seq 'fade-steps (+ 1 (ref seq 'fade-steps)))
           (setf! seq 'fade-count (ref seq 'fade-period)))))
  (when (ref seq 'active?)
    (tick-sound-stream! (ref seq 'stream) sp
      (lambda (kind channel first value)
        (if (= kind 15) (load-music-pattern! seq sp)
            (dispatch-note! seq sp samples kind channel first value))))
    (step-notes! seq)))
