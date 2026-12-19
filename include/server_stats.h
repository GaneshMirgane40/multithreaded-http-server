#ifndef SERVER_STATS_H
#define SERVER_STATS_H

#include <mutex>

class ServerStats
{
public:
    struct Snapshot
    {
        int total;
        int success;
        int notFound;
    };

private:
    int totalRequests;
    int successfulRequests;
    int notFoundRequests;

    mutable std::mutex statsMutex;

public:
    ServerStats();

    void incrementTotal();

    void incrementSuccess();

    void incrementNotFound();

    int getTotal() const;

    int getSuccess() const;

    int getNotFound() const;

    Snapshot getSnapshot() const;
};

#endif