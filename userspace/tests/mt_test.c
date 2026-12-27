#include <stdio.h>
#include <pthread.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static long counter = 0;

static void *worker(void *arg) {
    long id = (long)arg;
    for (int i = 0; i < 2000; i++) {
        pthread_mutex_lock(&lock);
        counter++;
        pthread_mutex_unlock(&lock);
    }
    printf("mt_test: thread %ld done\n", id);
    return (void *)id;
}

int main(void) {
    pthread_t t[2];
    for (long i = 0; i < 2; i++)
        if (pthread_create(&t[i], 0, worker, (void *)(i + 1)) != 0) {
            printf("mt_test: pthread_create failed\n");
            return 1;
        }
    for (int i = 0; i < 2; i++) {
        int rc = pthread_join(t[i], 0);
        printf("mt_test: join[%d] rc=%d tid=%lu\n", i, rc, (unsigned long)t[i]);
    }
    printf("mt_test: counter=%ld expected=4000 %s\n", counter, counter == 4000 ? "PASS" : "FAIL");
    return counter == 4000 ? 0 : 2;
}
