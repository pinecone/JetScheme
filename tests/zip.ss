(include "../lib/zip.ss")

;; One stored file named a. Its content is abc.
(define stored
  #u8(80 75 3 4 20 0 0 0 0 0 0 0 0 0 194 65 36 53 3 0 0 0 3 0 0 0 1 0 0 0 97 97 98 99
      80 75 1 2 20 0 20 0 0 0 0 0 0 0 0 0 194 65 36 53 3 0 0 0 3 0 0 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 97
      80 75 5 6 0 0 0 0 1 0 1 0 47 0 0 0 34 0 0 0 0 0))
(define archive (zip:%index stored))
($check (equal? (zip:entries archive) (vector "a")))
($check (zip:contains? archive "a"))
($check (not (zip:contains? archive "A")))
(setf! (zip:ref archive "a") 0 0)
($check (equal? (zip:ref archive "a") #u8(97 98 99)))
($check (= 3421780262 (zip:%crc32 #u8(49 50 51 52 53 54 55 56 57))))

;; Fixed, stored, then a dynamic block with overlapping matches.
($check (equal? (zip:%inflate #u8(75 76 74 6 0) 0 5 3) #u8(97 98 99)))
($check (equal? (zip:%inflate #u8(1 3 0 252 255 97 98 99) 0 8 3) #u8(97 98 99)))
(define compressed #u8(237 196 55 1 0 0 8 0 160 172 206 254 17 12 225 11 7 145 213 179 97 219 182 109 219 182 109 219 182 31 31))
(define repeated (zip:%inflate compressed 0 (bytevector-length compressed) 6000))
($check (= 2560021042 (zip:%crc32 repeated)))
(let loop ((index 0))
  (when (< index 6000)
    ($check (= (+ 97 (modulo index 6)) (ref repeated index)))
    (loop (+ index 1))))
