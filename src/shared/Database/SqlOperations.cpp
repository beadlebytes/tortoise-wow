/*
 * Copyright (C) 2005-2011 MaNGOS <http://getmangos.com/>
 * Copyright (C) 2009-2011 MaNGOSZero <https://github.com/mangos/zero>
 * Copyright (C) 2011-2016 Nostalrius <https://nostalrius.org>
 * Copyright (C) 2016-2017 Elysium Project <https://github.com/elysium-project>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include "SqlOperations.h"
#include "SqlDelayThread.h"
#include "DatabaseEnv.h"
#include "DatabaseImpl.h"
#include "Timer.h"
#include "ThreadPool.h"
#include "Config/Config.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

#define LOCK_DB_CONN(conn) SqlConnection::Lock guard(conn)

/// ---- ASYNC STATEMENTS / TRANSACTIONS ----

bool SqlPlainRequest::Execute(SqlConnection *conn)
{
    /// just do it
    LOCK_DB_CONN(conn);
    return conn->Execute(m_sql);
}

bool SqlMultilineRequest::Execute(SqlConnection* conn)
{
    LOCK_DB_CONN(conn);
    return conn->ExecuteMultiline(m_sql.c_str());
}

SqlTransaction::~SqlTransaction()
{
    while(!m_queue.empty())
    {
        delete m_queue.back();
        m_queue.pop_back();
    }
}

// D4 (planner's DB track, 2026-12-19): a transaction that hit a deadlock (MySQL 1213, ER_LOCK_DEADLOCK) was rolled back
// and dropped: 92 saves lost in one night. mangosd.conf Database.DeadlockRetries N (read once; 0 or 1 = one try, as
// before) runs a transaction up to N times while its failure is 1213, each time from a fresh START TRANSACTION after
// the ROLLBACK, with 10 ms x attempt between tries on a DB delay thread (at once on any other). Only on a database the world allowed at startup
// (AllowDeadlockRetry): the character DB, after it found no table that is not InnoDB, since a rollback cannot undo a
// MyISAM row (the reverted ccbce5d retry: double honor rows, a 1062 on the re-run). A retried transaction's statements
// are the strings and parameters built when it was queued: nothing is read again. The last MySQL errno of this thread
// comes from MySQLConnection (Execute, the transaction commands, prepared statements). Lines: "SQL transaction
// committed after N tries (deadlock)" and "SQL transaction lost after N tries (deadlock, M statements)".
thread_local uint32 g_lastMySqlErrno = 0;
// Set by SqlDelayThread::run. A transaction committed directly (CommitTransactionDirect: Player::SaveToDB(direct),
// Mail) runs on the world or a map thread: there the retry goes at once, without the wait (wow review).
thread_local bool g_sqlDelayThread = false;

namespace
{
std::atomic<Database const*> g_deadlockRetryDb[4] = {};

uint32 DeadlockTries()
{
    static uint32 const tries = uint32(std::max(1, std::min(5, sConfig.GetIntDefault("Database.DeadlockRetries", 0))));
    return tries;
}

bool DeadlockRetryAllowed(Database const& db)
{
    for (auto const& allowed : g_deadlockRetryDb)
        if (allowed.load(std::memory_order_acquire) == &db)
            return true;
    return false;
}
} // namespace

// World::SetInitialWorldSettings, after its engine check (declared there). Returns the tries now in force (1 = off).
uint32 AllowDeadlockRetry(Database const* db)
{
    if (DeadlockTries() <= 1 || !db)
        return 1;
    for (auto& slot : g_deadlockRetryDb)
    {
        Database const* expected = nullptr;
        if (slot.load() == db || slot.compare_exchange_strong(expected, db))
            return DeadlockTries();
    }
    return 1;
}

bool SqlTransaction::Execute(SqlConnection *conn)
{
    if(m_queue.empty())
        return true;

    LOCK_DB_CONN(conn);

    uint32 const tries = DeadlockRetryAllowed(conn->DB()) ? DeadlockTries() : 1;
    const int nItems = m_queue.size();
    for (uint32 attempt = 1; ; ++attempt)
    {
        // A fresh transaction each try: the previous one was rolled back (InnoDB also rolls a deadlock victim back).
        g_lastMySqlErrno = 0;
        conn->BeginTransaction();

        bool ok = true;
        for (int i = 0; i < nItems && ok; ++i)
            ok = m_queue[i]->Execute(conn);
        if (ok)
        {
            ok = conn->CommitTransaction();
            if (ok)
            {
                if (attempt > 1)
                    sLog.outString("SQL transaction committed after %u tries (deadlock)", attempt);
                return true;
            }
        }
        uint32 const errNo = g_lastMySqlErrno;
        conn->RollbackTransaction();

        if (errNo != 1213 || attempt >= tries)
        {
            if (errNo == 1213 && tries > 1)
                sLog.outErrorDb("SQL transaction lost after %u tries (deadlock, %d statements)", attempt, nItems);
            return false;
        }
        if (g_sqlDelayThread)
            std::this_thread::sleep_for(std::chrono::milliseconds(10 * attempt));
    }
}

SqlPreparedRequest::SqlPreparedRequest(int nIndex, SqlStmtParameters * arg ) : m_nIndex(nIndex), m_param(arg)
{
}

SqlPreparedRequest::~SqlPreparedRequest()
{
    delete m_param;
}

bool SqlPreparedRequest::Execute( SqlConnection *conn )
{
    LOCK_DB_CONN(conn);
    return conn->ExecuteStmt(m_nIndex, *m_param);
}

/// ---- ASYNC QUERIES ----

bool SqlQuery::Execute(SqlConnection *conn)
{
    if(!m_callback || !m_queue)
        return false;

    LOCK_DB_CONN(conn);
    /// execute the query and store the result in the callback
    m_callback->SetResult(conn->Query(m_sql));
    /// add the callback to the sql result queue of the thread it originated from
    m_queue->add(m_callback);

    return true;
}

void SqlResultQueue::Update(uint32 timeout)
{
    uint32 begin = WorldTimer::getMSTime();
    /// execute the callbacks waiting in the synchronization queue
    MaNGOS::IQueryCallback* callback = NULL;
    int n = 0;
    while (next(callback))
    {
        if (!callback->IsThreadSafe())
        {
            _threadUnsafeWaitingQueries.add(callback);
            ++numUnsafeQueries;
        }
        else
        {
            ++n;
            //caller->queue.add(callback);
            m_callbackThreads << [callback, n](){
                callback->Execute();
                delete callback;
            };
        }
    }
    std::future<void> job = m_callbackThreads->processWorkload();
    MaNGOS::IQueryCallback* s = NULL;
    while (_threadUnsafeWaitingQueries.next(s))
    {
        s->Execute();
        delete s;
        --numUnsafeQueries;
        if (timeout && WorldTimer::getMSTimeDiffToNow(begin) > timeout)
            break;
    }

    if (numUnsafeQueries > 1000) // Bottleneck here
        sLog.out(LOG_PERFORMANCE, "Database: %u unsafe queries remaining!", numUnsafeQueries);

    if (job.valid())
        job.wait();
}

#ifndef DO_POSTGRESQL
using SqlResultQueueWorker = ThreadPool::ThreadPool::MySQL<>;
#else
using SqlResultQueueWorker = ThreadPool::SingleQueue;
#endif

SqlResultQueue::SqlResultQueue(const char* Name) :
    numUnsafeQueries(0)
{
    char PoolName[128];
    sprintf(PoolName, "SqlCallback %s", Name);
    m_callbackThreads.reset(new ThreadPool(6, PoolName));
    m_callbackThreads->start<SqlResultQueueWorker>();
}

SqlResultQueue::~SqlResultQueue(){}

void SqlResultQueue::CancelAll()
{
    MaNGOS::IQueryCallback* cb;
    while (next(cb))
    {
        cb->SetResult(nullptr);
        cb->Execute();
        delete cb;
    }
}

bool SqlQueryHolder::Execute(MaNGOS::IQueryCallback * callback, Database *database, SqlResultQueue *queue)
{
    if(!callback || !database || !queue)
        return false;

    /// delay the execution of the queries, sync them with the delay thread
    /// which will in turn resync on execution (via the queue) and call back
    SqlQueryHolderEx *holderEx = new SqlQueryHolderEx(this, callback, queue, serialId);

    database->AddToSerialDelayQueue(holderEx);
    return true;
}

bool SqlQueryHolder::SetQuery(size_t index, const char *sql)
{
    if(m_queries.size() <= index)
    {
        sLog.outError("Query index (" SIZEFMTD ") out of range (size: " SIZEFMTD ") for query: %s", index, m_queries.size(), sql);
        return false;
    }

    if(m_queries[index].first != nullptr)
    {
        sLog.outError("Attempt assign query to holder index (" SIZEFMTD ") where other query stored (Old: [%s] New: [%s])",
            index,m_queries[index].first,sql);
        return false;
    }

    /// not executed yet, just stored (it's not called a holder for nothing)
    m_queries[index] = SqlResultPair(mangos_strdup(sql), (QueryResult*)nullptr);
    return true;
}

bool SqlQueryHolder::SetPQuery(size_t index, const char *format, ...)
{
    if(!format)
    {
        sLog.outError("Query (index: " SIZEFMTD ") is empty.",index);
        return false;
    }

    va_list ap;
    char szQuery [MAX_QUERY_LEN];
    va_start(ap, format);
    int res = vsnprintf( szQuery, MAX_QUERY_LEN, format, ap );
    va_end(ap);

    if(res==-1)
    {
        sLog.outError("SQL Query truncated (and not execute) for format: %s",format);
        return false;
    }

    return SetQuery(index,szQuery);
}

QueryResult* SqlQueryHolder::GetResult(size_t index)
{
    if(index < m_queries.size())
    {
        /// the query strings are freed on the first GetResult or in the destructor
        if(m_queries[index].first != nullptr)
        {
            delete [] (const_cast<char*>(m_queries[index].first));
            m_queries[index].first = nullptr;
        }
        /// when you get a result aways remember to delete it!
        return m_queries[index].second;
    }
    else
        return nullptr;
}

void SqlQueryHolder::SetResult(size_t index, QueryResult *result)
{
    /// store the result in the holder
    if(index < m_queries.size())
        m_queries[index].second = result;
}

SqlQueryHolder::~SqlQueryHolder()
{
    for(size_t i = 0; i < m_queries.size(); i++)
    {
        /// if the result was never used, free the resources
        /// results used already (getresult called) are expected to be deleted
        if(m_queries[i].first != nullptr)
        {
            delete [] (const_cast<char*>(m_queries[i].first));
            if(m_queries[i].second)
            {
                delete m_queries[i].second;
                m_queries[i].second = nullptr;
            }
        }
    }
}

void SqlQueryHolder::DeleteAllResults()
{
    for(size_t i = 0; i < m_queries.size(); i++)
    {
        /// if the result was never used, free the resources
        /// results used already (getresult called) are expected to be deleted
        if (m_queries[i].second != nullptr)
        {
            delete m_queries[i].second;
            m_queries[i].second = nullptr;
        }
    }
}

void SqlQueryHolder::SetSize(size_t size)
{
    /// to optimize push_back, reserve the number of queries about to be executed
    m_queries.resize(size);
}

bool SqlQueryHolderEx::Execute(SqlConnection *conn)
{
    if(!m_holder || !m_callback || !m_queue)
        return false;

    LOCK_DB_CONN(conn);
    /// we can do this, we are friends
    std::vector<SqlQueryHolder::SqlResultPair> &queries = m_holder->m_queries;
    for(size_t i = 0; i < queries.size(); i++)
    {
        /// execute all queries in the holder and pass the results
        char const *sql = queries[i].first;
        if (sql)
            m_holder->SetResult(i, conn->Query(sql));
    }

    /// sync with the caller thread
    m_queue->add(m_callback);

    return true;
}
